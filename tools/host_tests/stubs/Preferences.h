#pragma once
// Host-test stub for ESP-IDF's Preferences (NVS) API.
//
// Only the calls SlotManager.cpp uses are implemented, backed by an
// in-memory map so the LRU table and its format-version migration can be
// exercised without an ESP32 or NVS flash.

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

inline void resetAll()
{
    store().clear();
}

}  // namespace host_prefs

class Preferences {
public:
    bool begin(const char* name, bool readOnly = false)
    {
        ns_ = name ? name : "";
        readOnly_ = readOnly;
        return true;
    }

    void end() { ns_.clear(); }

    uint32_t getUInt(const char* key, uint32_t defaultValue = 0) const
    {
        const auto it = host_prefs::store()[ns_].values.find(key ? key : "");
        if (it == host_prefs::store()[ns_].values.end() ||
            it->second.size() != sizeof(uint32_t)) {
            return defaultValue;
        }
        uint32_t value = 0;
        std::memcpy(&value, it->second.data(), sizeof(value));
        return value;
    }

    size_t putUInt(const char* key, uint32_t value)
    {
        if (readOnly_) return 0;
        std::vector<uint8_t> bytes(sizeof(value));
        std::memcpy(bytes.data(), &value, sizeof(value));
        host_prefs::store()[ns_].values[key ? key : ""] = std::move(bytes);
        return sizeof(value);
    }

    size_t getBytesLength(const char* key) const
    {
        const auto it = host_prefs::store()[ns_].values.find(key ? key : "");
        return it == host_prefs::store()[ns_].values.end() ? 0 : it->second.size();
    }

    size_t getBytes(const char* key, void* out, size_t len) const
    {
        const auto it = host_prefs::store()[ns_].values.find(key ? key : "");
        if (it == host_prefs::store()[ns_].values.end()) return 0;
        if (it->second.size() > len) return 0;
        std::memcpy(out, it->second.data(), it->second.size());
        return it->second.size();
    }

    size_t putBytes(const char* key, const void* value, size_t len)
    {
        if (readOnly_) return 0;
        const uint8_t* p = static_cast<const uint8_t*>(value);
        host_prefs::store()[ns_].values[key ? key : ""] =
            std::vector<uint8_t>(p, p + len);
        return len;
    }

    bool remove(const char* key)
    {
        if (readOnly_) return false;
        return host_prefs::store()[ns_].values.erase(key ? key : "") > 0;
    }

    bool clear()
    {
        if (readOnly_) return false;
        host_prefs::store()[ns_].values.clear();
        return true;
    }

    bool isKey(const char* key) const
    {
        return host_prefs::store()[ns_].values.count(key ? key : "") > 0;
    }

private:
    std::string ns_;
    bool readOnly_ = false;
};
