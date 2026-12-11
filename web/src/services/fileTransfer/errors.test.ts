import { describe, expect, it } from "vitest";

import type { TFunction } from "i18next";

import en from "../../locales/en/translation.json";
import zhCN from "../../locales/zh-CN/translation.json";
import {
    FILE_ERROR_ABORTED,
    FILE_ERROR_NO_ACTIVE_TRANSFER,
    FileTransferCancelledError,
    FileTransferError,
    fileErrorToError,
    fileTransferErrorKey,
    isFileTransferCancelled,
    isStaleFileError,
    localizeFileTransferError,
    parseFileError,
    type FileTransferErrorCode,
} from "./errors";

/** FILE_ERROR fileData: id u32 LE + code u8 + len u8 + message. */
function fileError(transferId: number, code: number, message = ""): Uint8Array {
  const bytes = new TextEncoder().encode(message);
  const out = new Uint8Array(6 + bytes.length);
  new DataView(out.buffer).setUint32(0, transferId, true);
  out[4] = code;
  out[5] = bytes.length;
  out.set(bytes, 6);
  return out;
}

const CURRENT = 0xdeadbeef;

describe("parseFileError", () => {
  it("decodes the transferId, code and message", () => {
    const parsed = parseFileError(fileError(CURRENT, 2, "transfer already active"));
    expect(parsed).toEqual({
      transferId: CURRENT,
      code: 2,
      message: "transfer already active",
    });
  });

  it("rejects payloads too short to identify a transfer", () => {
    expect(parseFileError(new Uint8Array(0))).toBeNull();
    expect(parseFileError(new Uint8Array(5))).toBeNull();
  });

  it("does not read past a declared length that exceeds the payload", () => {
    const truncated = fileError(CURRENT, 3, "no matching transfer").slice(0, 9);
    const parsed = parseFileError(truncated);
    expect(parsed?.transferId).toBe(CURRENT);
    expect(parsed?.code).toBe(3);
    expect(parsed?.message).toBe("File transfer failed");
  });

  it("keeps the byte offsets independent of the underlying buffer offset", () => {
    // A subarray view must be read from its own base: fileData often comes from
    // a slice of a shared notification buffer.
    const backing = new Uint8Array(fileError(CURRENT, FILE_ERROR_ABORTED, "aborted").length + 8);
    backing.set(fileError(CURRENT, FILE_ERROR_ABORTED, "aborted"), 8);
    const view = backing.subarray(8);
    const parsed = parseFileError(view);
    expect(parsed?.transferId).toBe(CURRENT);
    expect(parsed?.message).toBe("aborted");
  });
});

describe("isStaleFileError", () => {
  it("accepts an error that names the current transfer", () => {
    const parsed = parseFileError(fileError(CURRENT, 3, "offset mismatch"))!;
    expect(isStaleFileError(parsed, CURRENT)).toBe(false);
  });

  it("drops a leftover error from the previous transfer", () => {
    // The firmware answers every chunk still in its queue after an abort; those
    // arrive while the next transfer is arming its waiters.
    const parsed = parseFileError(fileError(0x11111111, 3, "no matching transfer"))!;
    expect(isStaleFileError(parsed, CURRENT)).toBe(true);
  });

  it("drops everything while no transfer is active", () => {
    const parsed = parseFileError(fileError(CURRENT, 3, "no matching transfer"))!;
    expect(isStaleFileError(parsed, 0)).toBe(true);
  });

  it("treats a late ABORT reply as no error at all", () => {
    // 0x11 = nothing to cancel: the store already finished (success) or the
    // BEGIN never got that far (its own failure was reported separately).
    const parsed = parseFileError(fileError(CURRENT, FILE_ERROR_NO_ACTIVE_TRANSFER, "no active transfer"))!;
    expect(isStaleFileError(parsed, CURRENT)).toBe(true);
  });

  it("still reports a real abort for the current transfer", () => {
    const parsed = parseFileError(fileError(CURRENT, FILE_ERROR_ABORTED, "aborted"))!;
    expect(isStaleFileError(parsed, CURRENT)).toBe(false);
    expect(fileErrorToError(parsed).message).toBe("aborted (code 16)");
  });
});

describe("fileErrorToError", () => {
  it("keeps the firmware code on the error object", () => {
    const parsed = parseFileError(fileError(CURRENT, 1, "sha256 required"))!;
    const error = fileErrorToError(parsed) as Error & { code?: number };
    expect(error.message).toBe("sha256 required (code 1)");
    expect(error.code).toBe(1);
  });
});

describe("local file transfer errors", () => {
  const codes: FileTransferErrorCode[] = [
    "deviceNotReady",
    "notConnected",
    "emptyFile",
    "unavailable",
    "linkTooSmall",
    "fileTooLarge",
  ];

  it("maps every code to a files.errors key with text in both locales", () => {
    for (const code of codes) {
      const key = fileTransferErrorKey(code);
      expect(key).toBe(`files.errors.${code}`);
      const enText = (en.files.errors as Record<string, string>)[code];
      const zhText = (zhCN.files.errors as Record<string, string>)[code];
      expect(enText, `en ${key}`).toBeTruthy();
      expect(zhText, `zh ${key}`).toBeTruthy();
    }
  });

  it("translates the too-large message with the limit", () => {
    const calls: { key: string; options?: Record<string, unknown> }[] = [];
    const t = ((key: string, options?: Record<string, unknown>) => {
      calls.push({ key, options });
      return `translated:${key}`;
    }) as unknown as TFunction;
    const error = new FileTransferError(
      "fileTooLarge",
      "File is too large for the device (max 1097216 bytes)",
      { max: 1097216 },
    );

    expect(localizeFileTransferError(t, error)).toBe("translated:files.errors.fileTooLarge");
    expect(calls).toEqual([
      { key: "files.errors.fileTooLarge", options: { max: 1097216 } },
    ]);

    // The zh-CN template renders the limit and does not fall back to English.
    const template = (zhCN.files.errors as Record<string, string>).fileTooLarge;
    expect(template.replace("{{max}}", "1097216")).toContain("1097216");
    expect(template).toContain("超过设备上限");
  });

  it("returns null for errors that are not FileTransferError", () => {
    expect(localizeFileTransferError(((k: string) => k) as unknown as TFunction, new Error("Chunk ACK timeout"))).toBeNull();
    expect(localizeFileTransferError(((k: string) => k) as unknown as TFunction, "not an error")).toBeNull();
  });
});

describe("file transfer cancellation", () => {
  it("classifies a cancelled transfer separately from a failure", () => {
    expect(isFileTransferCancelled(new FileTransferCancelledError())).toBe(true);
    // Message equality is not enough: a genuine failure may mention the word.
    expect(isFileTransferCancelled(new Error("Transfer cancelled"))).toBe(false);
  });
});
