// Regression for FIX_PLAN B07-R1: nanopb's `max_size` for a `string` field is
// the array length *including* the terminating NUL, so `max_size:120` produced
// `char name[120]` and accepted only 119 content bytes. pb_dec_string() rejects
// the 120th byte with "string overflow", which fails the whole EncryptedData
// decode: the firmware logged one line and returned, and the app only ever saw
// its 5 s "File begin timeout".
//
// The test drives the real generated schema, so it fails if shared/toothpacket
// .options drifts below what docs/PROTOCOL.md promises (name 120 B, mime 40 B)
// while the web client keeps sending that much.
//
// Build: tools/test_file_begin_bounds.sh

#include "toothpacket.pb.h"

#include <pb_decode.h>
#include <pb_encode.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool cond, const std::string& what)
{
    if (!cond) {
        failures++;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

// The content limits the protocol promises (docs/PROTOCOL.md,
// docs/FILE_TRANSFER.md) and that web/src/context/BLEContext.tsx sends at
// MTU >= 400.
constexpr size_t kMaxNameBytes = 120;
constexpr size_t kMaxMimeBytes = 40;

// Minimal protobuf writer, enough to express field lengths an encoder built on
// the struct cannot (that is the whole point of the overflow case).
void putVarint(std::vector<uint8_t>& out, uint64_t value)
{
    do {
        uint8_t byte = static_cast<uint8_t>(value & 0x7f);
        value >>= 7;
        if (value != 0) byte |= 0x80;
        out.push_back(byte);
    } while (value != 0);
}

void putBytesField(std::vector<uint8_t>& out, uint32_t field, const std::string& value)
{
    putVarint(out, (static_cast<uint64_t>(field) << 3) | 2);
    putVarint(out, value.size());
    out.insert(out.end(), value.begin(), value.end());
}

void putVarintField(std::vector<uint8_t>& out, uint32_t field, uint64_t value)
{
    putVarint(out, static_cast<uint64_t>(field) << 3);
    putVarint(out, value);
}

// EncryptedData{ packetType = FILE_TRANSFER, fileBeginPacket{ name, mime } }
std::vector<uint8_t> wireBegin(const std::string& name, const std::string& mime)
{
    std::vector<uint8_t> nested;
    putBytesField(nested, 2, name); // FileBeginPacket.name
    putBytesField(nested, 5, mime); // FileBeginPacket.mime

    std::vector<uint8_t> outer;
    putVarintField(outer, 1, toothpaste_EncryptedData_PacketType_FILE_TRANSFER);
    putBytesField(outer, 9, std::string(nested.begin(), nested.end())); // fileBeginPacket
    return outer;
}

// Decode the way the firmware does. Returns false on any nanopb error — that
// path is exactly the one that used to end in a silent 5 s timeout.
bool decodeBegin(const std::vector<uint8_t>& wire, std::string* name,
                 std::string* mime, std::string* error)
{
    toothpaste_EncryptedData e = toothpaste_EncryptedData_init_default;
    pb_istream_t stream = pb_istream_from_buffer(wire.data(), wire.size());
    if (!pb_decode(&stream, toothpaste_EncryptedData_fields, &e)) {
        if (error) *error = PB_GET_ERROR(&stream);
        return false;
    }
    if (e.which_packetData != toothpaste_EncryptedData_fileBeginPacket_tag) {
        if (error) *error = "wrong oneof branch";
        return false;
    }
    if (name) *name = e.packetData.fileBeginPacket.name;
    if (mime) *mime = e.packetData.fileBeginPacket.mime;
    return true;
}

void expectAccepted(size_t nameBytes, size_t mimeBytes)
{
    const std::string name(nameBytes, 'n');
    const std::string mime(mimeBytes, 'm');
    std::string gotName;
    std::string gotMime;
    std::string error;
    const std::string label = "name=" + std::to_string(nameBytes)
                            + " mime=" + std::to_string(mimeBytes);
    const bool ok = decodeBegin(wireBegin(name, mime), &gotName, &gotMime, &error);
    check(ok, label + " must decode" + (ok ? "" : " (" + error + ")"));
    if (!ok) return;
    check(gotName.size() == nameBytes, label + ": name length preserved");
    check(gotMime.size() == mimeBytes, label + ": mime length preserved");
}

void expectRejected(size_t nameBytes, size_t mimeBytes, const std::string& why)
{
    const std::string name(nameBytes, 'n');
    const std::string mime(mimeBytes, 'm');
    std::string error;
    const std::string label = "name=" + std::to_string(nameBytes)
                            + " mime=" + std::to_string(mimeBytes);
    check(!decodeBegin(wireBegin(name, mime), nullptr, nullptr, &error),
          label + " must be rejected: " + why);
    check(error.find("overflow") != std::string::npos,
          label + " must fail with string overflow, got: " + error);
}

void testFieldCapacityMatchesProtocol()
{
    check(sizeof(toothpaste_FileBeginPacket::name) == kMaxNameBytes + 1,
          "name array must be 121 B (120 content + NUL)");
    check(sizeof(toothpaste_FileBeginPacket::mime) == kMaxMimeBytes + 1,
          "mime array must be 41 B (40 content + NUL)");
}

void testBoundary()
{
    // The pre-fix failure points: exactly 120 name bytes, exactly 40 mime bytes,
    // and both at once — the MTU >= 400 packet the web client builds.
    expectAccepted(kMaxNameBytes, 0);
    expectAccepted(0, kMaxMimeBytes);
    expectAccepted(kMaxNameBytes, kMaxMimeBytes);
    expectAccepted(kMaxNameBytes, 9);

    // Values below the limits must keep working.
    expectAccepted(kMaxNameBytes - 1, kMaxMimeBytes - 1);
    expectAccepted(8, 9);
    expectAccepted(0, 0);
}

void testMultibyteBoundary()
{
    // 40 CJK characters are 120 bytes. The web client used to measure them in
    // UTF-16 units, so 40 "characters" of MIME went out as 120 bytes.
    std::string cjk;
    for (int i = 0; i < 40; i++) cjk += "\xe5\xad\xa3"; // 季, 3 bytes each
    expectAccepted(cjk.size(), 0);

    expectAccepted(0, 10 * std::string("\xe5\xad\xa3").size());
}

void testOnePastTheLimitIsStillRejected()
{
    // The fix raises the capacity to the documented limit; it must not silence
    // nanopb's check. A 121 B name or a 41 B MIME still fails the decode.
    expectRejected(kMaxNameBytes + 1, 0, "one byte past the name limit");
    expectRejected(0, kMaxMimeBytes + 1, "one byte past the mime limit");
}

} // namespace

int main()
{
    testFieldCapacityMatchesProtocol();
    testBoundary();
    testMultibyteBoundary();
    testOnePastTheLimitIsStillRejected();

    if (failures != 0) {
        std::fprintf(stderr, "file_begin_bounds: %d check(s) FAILED\n", failures);
        return 1;
    }
    std::printf("file_begin_bounds: PASS (name<=%zu B, mime<=%zu B)\n",
                kMaxNameBytes, kMaxMimeBytes);
    return 0;
}
