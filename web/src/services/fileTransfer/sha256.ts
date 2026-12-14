// Incremental SHA-256 over a file read in bounded slices.
//
// The old transfer path did `await file.arrayBuffer()` and hashed the whole
// file with Web Crypto. That made the browser's peak memory grow with the file
// size, which is exactly what the streaming transfer was meant to remove: a
// 256 MB file needed 256 MB of heap before the first chunk went out.
//
// `crypto.subtle.digest` has no incremental interface, so the digest comes from
// @noble/hashes (already in the dependency tree through the PQC packages, now a
// direct dependency). It is pure JS and fast enough that hashing a 64 MB file
// takes a fraction of the BLE time; the point is the bounded buffer, not speed.

import { sha256 } from "@noble/hashes/sha2.js";

/** Bytes read per slice while hashing. One slice is the peak allocation. */
export const FILE_HASH_SLICE_BYTES = 4 * 1024 * 1024;

export type SliceReader = (start: number, end: number) => Promise<ArrayBuffer>;

/**
 * SHA-256 of `size` bytes, read through `read` in slices of at most
 * `sliceBytes`. The returned digest is the same 32-byte value Web Crypto
 * produces for the whole file.
 *
 * `onSlice` runs after each slice with the number of bytes hashed so far. It is
 * on the read path, so a caller can report progress or abort by throwing: the
 * exception propagates and no further slice is read.
 *
 * A zero-length file hashes the empty input; callers reject empty files earlier
 * (a file transfer needs at least one chunk).
 */
export async function sha256Slices(
    size: number,
    read: SliceReader,
    sliceBytes: number = FILE_HASH_SLICE_BYTES,
    onSlice?: (hashed: number) => void,
): Promise<Uint8Array> {
    if (!Number.isFinite(size) || size < 0) {
        throw new Error(`invalid file size ${size}`);
    }
    if (!Number.isFinite(sliceBytes) || sliceBytes <= 0) {
        throw new Error(`invalid slice size ${sliceBytes}`);
    }

    const hash = sha256.create();
    for (let offset = 0; offset < size; offset += sliceBytes) {
        const end = Math.min(offset + sliceBytes, size);
        const buffer = await read(offset, end);
        if (buffer.byteLength !== end - offset) {
            // A short read would hash a file that is not the one being sent;
            // fail instead of producing a digest for the wrong bytes.
            throw new Error(
                `short read: wanted ${end - offset} bytes at ${offset}, got ${buffer.byteLength}`,
            );
        }
        hash.update(new Uint8Array(buffer));
        onSlice?.(end);
    }
    return hash.digest();
}
