#include "storage/StorageCrypto.h"

namespace storage {

void secureZero(void* data, size_t len)
{
  if (data == nullptr) {
    return;
  }
  auto* p = static_cast<volatile uint8_t*>(data);
  while (len-- > 0) {
    *p++ = 0;
  }
}

}  // namespace storage
