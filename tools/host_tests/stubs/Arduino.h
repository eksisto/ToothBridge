#pragma once
// Host-test stub for the small Arduino surface SecureSession needs: the String
// wrapper around std::string. No ESP-IDF or Arduino runtime is involved.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

class String {
public:
    String() = default;
    String(const char* s) : value_(s ? s : "") {}
    String(const std::string& s) : value_(s) {}

    String& operator=(const char* s)
    {
        value_ = s ? s : "";
        return *this;
    }
    String& operator=(const std::string& s)
    {
        value_ = s;
        return *this;
    }

    const char* c_str() const { return value_.c_str(); }
    size_t length() const { return value_.size(); }
    bool operator==(const char* s) const { return value_ == (s ? s : ""); }

private:
    std::string value_;
};
