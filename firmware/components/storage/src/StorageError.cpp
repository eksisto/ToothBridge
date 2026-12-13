#include "storage/StorageError.h"

namespace storage {

const char* StorageErrorName(int err)
{
  switch (err) {
    case kStorageOk:
      return "ok";
    case kStorageErrInvalid:
      return "invalid argument";
    case kStorageErrNoMedium:
      return "no medium";
    case kStorageErrNoVolume:
      return "no volume";
    case kStorageErrForeign:
      return "foreign volume";
    case kStorageErrNeedsFormat:
      return "needs format";
    case kStorageErrIo:
      return "medium i/o failed";
    case kStorageErrCrypto:
      return "crypto failed";
    case kStorageErrUnsupported:
      return "unsupported";
    case kStorageErrNotReady:
      return "not ready";
    case kStorageErrRange:
      return "sector range outside the volume";
  }
  return "unknown";
}

}  // namespace storage
