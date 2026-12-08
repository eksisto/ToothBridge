#pragma once

#include <cstdint>

#include "ff.h"

namespace storage {
class StorageManager;
}

// FatFS diskio glue for the encrypted volume.
//
// Split out of mscSpike.cpp because it owns three things the rest of the file
// must not duplicate: the registered pdrv, the drive letter used to build every
// path, and the translation from StorageManager return codes to DRESULT.
//
// Ordering matters and is enforced by the functions here: bind() must run before
// anything mounts or formats, because f_mkfs asks the diskio layer for
// GET_SECTOR_COUNT and an unregistered driver answers with a null pointer.
namespace mscdisk {

// Points the diskio layer at `manager` and registers the driver on the first
// free FatFS pdrv. The drive letter is taken from the manager, which owns it.
// Returns false when FatFS has no free slot.
//
// Safe to call twice: the second call only rebinds the manager.
bool bind(storage::StorageManager* manager);

// Unregisters the driver and forgets the pdrv. Only needed when init fails
// after bind() succeeded; a running firmware keeps the driver registered for the
// whole uptime and switches volumes with f_mount() instead.
void unbind();

// True once bind() has succeeded.
bool bound();

// Drive prefix ("0:") of the registered pdrv. Empty before bind().
const char* drive();

// Builds "<drive>/<name>" in a rotating set of static buffers, so two calls can
// appear in one expression such as f_rename(Path("A.TMP"), Path("A.BIN")).
//
// Not task-safe: every caller runs on the task that owns the volume, and the MSC
// callbacks do not use paths at all. Phase 2 must keep that true or replace the
// buffers with caller-supplied ones.
const char* Path(const char* name);

}  // namespace mscdisk
