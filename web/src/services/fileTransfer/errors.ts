// FILE_ERROR decoding and routing (FIX_PLAN PH-13 / B07-R1).
//
// Two defects met in this branch:
//
//   - FILE_ERROR did not compare the transferId, so a late error for the
//     previous transfer rejected the waiters the new one had just armed. The
//     firmware emits one 0x10 "aborted" and a burst of 0x03 "no matching
//     transfer" for every leftover chunk, so a quick retry reported an error
//     that belonged to the attempt before it.
//   - A late ABORT (the client's store timeout fired after the store finished)
//     was answered with 0x10 "aborted", turning a successful store into a
//     failure. The firmware now answers 0x11 "no active transfer" in that case,
//     and this module treats it as a no-op instead of an error.
//
// Kept out of BLEContext so the rules are testable without a provider.

import type { TFunction } from "i18next";

/** FILE_ERROR code for a transfer the firmware really cancelled. */
export const FILE_ERROR_ABORTED = 0x10;

/** FILE_ERROR code for an ABORT (or CHUNK/END) with nothing active. */
export const FILE_ERROR_NO_ACTIVE_TRANSFER = 0x11;

export interface FileErrorInfo {
  /** transferId carried in the first four bytes of fileData. */
  transferId: number;
  /** Firmware error code, byte 4. */
  code: number;
  /** Human-readable message, bytes 6..6+len. */
  message: string;
}

/**
 * Decode `ResponsePacket.fileData` for a FILE_ERROR. Returns null when the
 * payload is too short to carry an id + code + length, which the caller should
 * ignore rather than attribute to the current transfer.
 */
export function parseFileError(fileData: Uint8Array): FileErrorInfo | null {
  if (!fileData || fileData.length < 6) return null;
  const view = new DataView(fileData.buffer, fileData.byteOffset, fileData.byteLength);
  const transferId = view.getUint32(0, true);
  const code = fileData[4];
  const len = fileData[5];
  const message = fileData.length >= 6 + len
    ? new TextDecoder().decode(fileData.slice(6, 6 + len))
    : "File transfer failed";
  return { transferId, code, message };
}

/**
 * True when the error belongs to somebody else: another transfer's id, or a
 * "nothing to cancel" answer that says the file was already stored.
 *
 * A 0x11 is never an error for the current transfer. It means the firmware had
 * no active transfer when the ABORT arrived — either the store had already
 * finished (success) or the transfer never started (its BEGIN failed, and that
 * failure was reported separately).
 */
export function isStaleFileError(
  error: FileErrorInfo,
  currentTransferId: number,
): boolean {
  if (error.code === FILE_ERROR_NO_ACTIVE_TRANSFER) return true;
  if (currentTransferId === 0) return true;
  return error.transferId !== currentTransferId;
}

/** An Error carrying the firmware's code, for the waiters. */
export function fileErrorToError(error: FileErrorInfo): Error {
  const wrapped = new Error(`${error.message} (code ${error.code})`);
  (wrapped as Error & { code?: number }).code = error.code;
  return wrapped;
}

/**
 * Local reason a transfer never started or could not continue.
 *
 * The message stays English for logs and non-UI callers; the UI translates by
 * code so a zh-CN session does not mix "文件传输" with a raw English sentence.
 */
export type FileTransferErrorCode =
  | "deviceNotReady"
  | "notConnected"
  | "emptyFile"
  | "unavailable"
  | "linkTooSmall"
  | "fileTooLarge";

export class FileTransferError extends Error {
  readonly code: FileTransferErrorCode;
  readonly params: Record<string, string | number>;

  constructor(
    code: FileTransferErrorCode,
    message: string,
    params: Record<string, string | number> = {},
  ) {
    super(message);
    this.name = "FileTransferError";
    this.code = code;
    this.params = params;
  }
}

/** i18n key for a transfer error code (`files.errors.<code>`). */
export function fileTransferErrorKey(code: FileTransferErrorCode): string {
  return `files.errors.${code}`;
}

/** The user pressed Cancel; this is an outcome, not a failure. */
export class FileTransferCancelledError extends Error {
  constructor() {
    super("Transfer cancelled");
    this.name = "FileTransferCancelledError";
  }
}

export function isFileTransferCancelled(
  error: unknown,
): error is FileTransferCancelledError {
  return error instanceof FileTransferCancelledError;
}

/** Resolve a FileTransferError through the supplied translator; null otherwise. */
export function localizeFileTransferError(
  t: TFunction,
  error: unknown,
): string | null {
  if (!(error instanceof FileTransferError)) return null;
  return t(fileTransferErrorKey(error.code), error.params);
}
