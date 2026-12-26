#pragma once
// Host-test stub for ESP-IDF's NVS-backed Preferences API.
//
// Backed by an in-memory map, so KeyStore's "generate once, then load the same
// key" behaviour can be exercised without an ESP32 or NVS flash.
//
// It models the NVS behaviour the storage code has to survive, not just the
// calls it makes:
//
//   * a namespace that was never created cannot be opened read-only
//     (nvs_open returns NOT_FOUND and Preferences::begin returns false),
//   * a missing key and an unreadable NVS are different answers,
//   * the NVS can be made unreadable or unwritable for a whole test, which is
//     how "a read error must not mint a new key" gets tested.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace host_prefs {

struct Namespace {
    std::map<std::string, std::vector<uint8_t>> values;
};

inline std::map<std::string, Namespace>& store()
{
    static std::map<std::string, Namespace> s;
    return s;
}

// Whole-test faults, cleared by resetAll(). Both make every open fail, which is
// what a corrupt NVS partition or a busy NVS lock looks like from here.
inline bool& broken()
{
    static bool flag = false;
    return flag;
}

inline bool& readOnlyNvs()
{
    static bool flag = false;
    return flag;
}

// Opens work and reads work, but every putBytes fails. This is the case that
// matters for KeyStore: the namespace is there, the write is refused (out of
// space, read-only partition, NVS lock), and no key may be handed out.
inline bool& writeBlocked()
{
    static bool flag = false;
    return flag;
}

// Opens work, putBytes reports success, and nothing is stored. This is the
// failure the write-back read-back exists for: a write that says it landed but
// did not (page lost, cache not committed, flash retirement). KeyStore must not
// hand out a key that a reboot will not find.
inline bool& writeDropped()
{
    static bool flag = false;
    return flag;
}

inline void resetFaults()
{
    broken() = false;
    readOnlyNvs() = false;
    writeBlocked() = false;
    writeDropped() = false;
}

inline void resetAll()
{
    store().clear();
    resetFaults();
}

inline bool namespaceExists(const char* name)
{
    return store().count(name ? name : "") > 0;
}

}  // namespace host_prefs

class Preferences {
public:
    bool begin(const char* name, bool readOnly = false)
    {
        if (host_prefs::broken()) {
            return false;
        }
        const std::string ns = name ? name : "";
        if (readOnly && !host_prefs::namespaceExists(ns.c_str())) {
            // NVS_READONLY on an empty namespace returns NOT_FOUND. Code that
            // assumes otherwise is wrong on the device and would pass with a
            // laxer stub.
            return false;
        }
        if (!readOnly && host_prefs::readOnlyNvs()) {
            return false;
        }
        ns_ = ns;
        readOnly_ = readOnly;
        started_ = true;
        if (!readOnly_) {
            host_prefs::store()[ns_];  // create on open for writing
        }
        return true;
    }

    void end()
    {
        ns_.clear();
        started_ = false;
    }

    uint32_t getUInt(const char* key, uint32_t defaultValue = 0) const
    {
        const auto it = values().find(key ? key : "");
        if (it == values().end() || it->second.size() != sizeof(uint32_t)) {
            return defaultValue;
        }
        uint32_t value = 0;
        std::memcpy(&value, it->second.data(), sizeof(value));
        return value;
    }

    size_t putUInt(const char* key, uint32_t value)
    {
        if (!writable()) return 0;
        std::vector<uint8_t> bytes(sizeof(value));
        std::memcpy(bytes.data(), &value, sizeof(value));
        values()[key ? key : ""] = std::move(bytes);
        return sizeof(value);
    }

    size_t getBytesLength(const char* key) const
    {
        const auto it = values().find(key ? key : "");
        return it == values().end() ? 0 : it->second.size();
    }

    size_t getBytes(const char* key, void* out, size_t len) const
    {
        const auto it = values().find(key ? key : "");
        if (it == values().end()) return 0;
        if (it->second.size() > len) return 0;
        const size_t n = it->second.size();
        std::memcpy(out, it->second.data(), n);
        return n;
    }

    size_t putBytes(const char* key, const void* value, size_t len)
    {
        if (!writable() || value == nullptr || len == 0) return 0;
        if (host_prefs::writeBlocked()) return 0;
        if (host_prefs::writeDropped()) return len;  // lie: nothing is stored
        const uint8_t* p = static_cast<const uint8_t*>(value);
        values()[key ? key : ""] = std::vector<uint8_t>(p, p + len);
        return len;
    }

    bool remove(const char* key)
    {
        if (!writable()) return false;
        return values().erase(key ? key : "") > 0;
    }

    bool clear()
    {
        if (!writable()) return false;
        values().clear();
        return true;
    }

    bool isKey(const char* key) const
    {
        return values().count(key ? key : "") > 0;
    }

    // String helpers used by SecureSession's device-name functions. The
    // SecureSession host test only compiles those functions, never calls
    // them, so returning the raw stored C string is enough here.
    const char* getString(const char* key, const char* defaultValue = "") const
    {
        const auto it = values().find(key ? key : "");
        if (it == values().end() || it->second.empty()) return defaultValue;
        return reinterpret_cast<const char*>(it->second.data());
    }

    bool putString(const char* key, const char* value)
    {
        if (!writable() || value == nullptr) return false;
        return putBytes(key, value, std::strlen(value) + 1) > 0;
    }

private:
    bool writable() const { return started_ && !readOnly_; }

    std::map<std::string, std::vector<uint8_t>>& values() const
    {
        return host_prefs::store()[ns_].values;
    }

    std::string ns_;
    bool readOnly_ = false;
    bool started_ = false;
};
