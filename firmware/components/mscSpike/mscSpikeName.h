#pragma once

#include <cctype>
#include <cstddef>
#include <cstring>
#include <strings.h>

namespace mscspike {

// Names whose base (without extension) is a reserved Windows device name.
inline bool isReservedBaseName(const char* name)
{
  char base[8] = {};
  size_t n = 0;
  for (size_t i = 0; name[i] != '\0' && name[i] != '.' && n + 1 < sizeof(base); i++) {
    base[n++] = (char)toupper((unsigned char)name[i]);
  }
  base[n] = '\0';
  static const char* reserved[] = {
      "CON", "PRN", "AUX", "NUL",
      "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
      "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
  };
  for (const char* r : reserved) {
    if (strcmp(base, r) == 0) return true;
  }
  return false;
}

inline bool prefixUnderscore(char* out, size_t outlen)
{
  const size_t len = strlen(out);
  if (len + 2 > outlen) return false;
  memmove(out + 1, out, len + 1);
  out[0] = '_';
  return true;
}

// Sanitize an upload name for UPLOADS/. Besides the Windows-hostile rules,
// TPART.TMP is reserved for the store temp file: FAT is case-insensitive, so
// an upload with that name would alias final_path and tmp_path in storeStaged()
// / storeFile(). Prefix it so it lands as a normal file instead.
inline bool sanitizeName(const char* in, char* out, size_t outlen)
{
  if (in == nullptr || out == nullptr || outlen < 2) return false;

  size_t j = 0;
  for (size_t i = 0; in[i] != '\0' && j + 1 < outlen; i++) {
    unsigned char c = (unsigned char)in[i];
    if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
        c == '"' || c == '<' || c == '>' || c == '|') {
      out[j++] = '_';
    } else {
      out[j++] = (char)c;
    }
  }
  out[j] = '\0';

  // Trim leading/trailing spaces and dots (Windows-hostile names).
  size_t first = 0;
  while (out[first] == ' ' || out[first] == '.') first++;
  size_t len = strlen(out + first);
  while (len > 0 && (out[first + len - 1] == ' ' || out[first + len - 1] == '.')) {
    len--;
  }
  if (len == 0) {
    strncpy(out, "FILE.BIN", outlen - 1);
    out[outlen - 1] = '\0';
    return true;
  }
  if (first > 0) {
    memmove(out, out + first, len);
  }
  out[len] = '\0';

  if (isReservedBaseName(out)) {
    if (!prefixUnderscore(out, outlen)) return false;
  }
  if (strcasecmp(out, "TPART.TMP") == 0) {
    if (!prefixUnderscore(out, outlen)) return false;
  }
  return true;
}

}  // namespace mscspike
