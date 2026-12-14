// Time budgets for the BLE file transfer (FIX_PLAN B07-R2).
//
// The firmware writes the file only on END: it detaches the USB volume, mounts
// FAT, writes in 16 KiB pieces through the encrypted block device, syncs,
// renames, unmounts and re-attaches. On the internal volume the bytes come from
// PSRAM; on an SD card they are copied out of the staging area, which adds one
// read per block. Measured on a SuperMini that is ~16 s/MB
// (docs/FILE_TRANSFER.md, 1 MB in 15.97 s), and the storage layer moved to
// AES-XTS per sector since, so the same file is slower.
//
// A fixed 30 s therefore failed files near the advertised `maxFile` (1.83 MB)
// while the firmware had in fact written them correctly — the user saw "store
// timeout" for a transfer that landed. The budget is a function of the file
// size so that larger volumes and slower parts keep working.

/**
 * Fixed part of the store budget: detach (500 ms), mount, rename, unmount,
 * re-attach, plus the notify round trip.
 */
export const STORE_TIMEOUT_BASE_MS = 20_000;

/** Per-megabyte allowance, rounded up. Measured ~16 s/MB; 25 s leaves ~50%. */
export const STORE_TIMEOUT_PER_MB_MS = 25_000;

/** How long the firmware may take to acknowledge FILE_BEGIN. */
export const BEGIN_TIMEOUT_MS = 5_000;

/**
 * Budget for an SD format. A normal format writes only the header and the FAT
 * tables, but a secure erase asks the card to erase every block and some cards
 * take minutes. The firmware answers when the volume is mounted again, so this
 * is the ceiling for the whole operation, not a progress interval.
 */
export const FORMAT_TIMEOUT_MS = 15 * 60_000;

/** How long a batch of 8 chunks may take before its FILE_ACK. */
export const ACK_TIMEOUT_MS = 5_000;

/**
 * Budget for the firmware to store `sizeBytes` and answer FILE_OK.
 *
 * The per-megabyte term is applied to the whole megabytes plus one, so a
 * 1.83 MB file gets two units instead of one: rounding down would put the
 * budget back at the value that failed on hardware.
 *
 * The same budget covers the staged path, where 256 MB is the largest file a
 * card can hold: that is ~1.8 hours, far above the measured copy rate.
 */
export function storeTimeoutMs(sizeBytes: number): number {
  const safe = Number.isFinite(sizeBytes) && sizeBytes > 0 ? sizeBytes : 0;
  const megabytes = Math.ceil(safe / (1024 * 1024));
  return STORE_TIMEOUT_BASE_MS + megabytes * STORE_TIMEOUT_PER_MB_MS;
}
