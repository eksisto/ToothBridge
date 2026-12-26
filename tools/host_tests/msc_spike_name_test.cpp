// Host tests for mscSpike upload-name sanitizing.
//
// The store path writes UPLOADS/TPART.TMP before renaming to the requested
// name. FAT is case-insensitive, so an upload literally named TPART.TMP would
// alias final_path and tmp_path, be unlinked, and lose data. sanitizeName()
// must prefix the reserved temp name while keeping the existing Windows rules.

#include "mscSpikeName.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int failures = 0;

void check(bool cond, const std::string& what)
{
    if (!cond) {
        failures++;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

std::string sanitize(const char* in)
{
    char out[128] = {};
    if (!mscspike::sanitizeName(in, out, sizeof(out))) return "<invalid>";
    return out;
}

void expectSanitized(const char* in, const char* expected)
{
    const std::string got = sanitize(in);
    if (got != expected) {
        check(false, std::string("sanitizeName(") + in + ") = " + got +
                         ", expected " + expected);
    }
    check(got != "TPART.TMP" &&
              strcasecmp(got.c_str(), "TPART.TMP") != 0,
          std::string("output for ") + in + " must not alias the temp file");
}

}  // namespace

int main()
{
    expectSanitized("photo.jpg", "photo.jpg");
    expectSanitized("TPART.TMP", "_TPART.TMP");
    expectSanitized("tpart.tmp", "_tpart.tmp");
    expectSanitized("Tpart.Tmp", "_Tpart.Tmp");
    expectSanitized(" TPART.TMP ", "_TPART.TMP");
    expectSanitized("TPART.TMP.", "_TPART.TMP");
    expectSanitized("..TPART.TMP", "_TPART.TMP");
    expectSanitized("TPART.TMPX", "TPART.TMPX");
    expectSanitized("TPART.TM", "TPART.TM");
    expectSanitized("CON", "_CON");
    expectSanitized("con.txt", "_con.txt");
    expectSanitized("a/b:c", "a_b_c");
    expectSanitized("   ...   ", "FILE.BIN");
    expectSanitized("bad\x01name", "bad_name");

    // Too small an output buffer cannot host the underscore prefix.
    char small[10] = {};
    check(!mscspike::sanitizeName("TPART.TMP", small, sizeof(small)),
          "TPART.TMP rejected when buffer lacks room for the prefix");
    check(!mscspike::sanitizeName("ok", nullptr, 10), "null output rejected");
    check(!mscspike::sanitizeName(nullptr, small, sizeof(small)),
          "null input rejected");
    char tiny[1] = {};
    check(!mscspike::sanitizeName("x", tiny, sizeof(tiny)),
          "1-byte output buffer rejected");

    if (failures != 0) {
        std::fprintf(stderr, "mscSpike name: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("mscSpike name: PASS (TPART.TMP alias and reserved names)");
    return 0;
}
