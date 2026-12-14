#include "storage/StorageCrypto.h"

namespace storage {

bool PassthroughXtsCipher::setKey(const uint8_t key[kXtsKeyBytes])
{
  (void)key;
  return true;
}

bool PassthroughXtsCipher::crypt(Direction direction,
                                 const uint8_t tweak[kXtsTweakBytes],
                                 uint8_t sector[kSectorSize])
{
  (void)direction;
  (void)tweak;
  (void)sector;
  return true;
}

void PassthroughXtsCipher::clear() {}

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
