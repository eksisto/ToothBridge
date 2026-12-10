import { readFileSync } from "node:fs";
import { describe, expect, it } from "vitest";

import { HandshakeReassembler } from "./handshake";

// Replays shared/handshake_vectors.txt. The firmware host test and the Python
// probe read the same file, so a limit changed on only one side fails CI.
//
// Format: see the header of shared/handshake_vectors.txt.

function fragmentBytes(fragIndex: number, len: number): Uint8Array {
    const out = new Uint8Array(len);
    for (let i = 0; i < len; i++) {
        out[i] = (fragIndex * 53 + i * 31 + 7) & 0xff;
    }
    return out;
}

describe("handshake reassembly conformance vectors", () => {
    it("matches shared/handshake_vectors.txt", () => {
        const path = new URL("../../../../shared/handshake_vectors.txt", import.meta.url);
        const lines = readFileSync(path, "utf8").split("\n");

        const reassembler = new HandshakeReassembler();
        let expected: number[] = [];
        const failures: string[] = [];

        const fail = (lineNo: number, message: string): void => {
            failures.push(`line ${lineNo}: ${message}`);
        };

        lines.forEach((raw, index) => {
            const lineNo = index + 1;
            const line = raw.trim();
            if (line === "" || line.startsWith("#")) return;

            const parts = line.split(/\s+/);
            const op = parts[0];

            if (op === "feed") {
                if (parts.length !== 7) {
                    fail(lineNo, "malformed feed line");
                    return;
                }
                const [type, fragIndex, fragCount, dataLen, nowMs] = parts.slice(1, 6).map(Number);
                const want = parts[6];
                if (![type, fragIndex, fragCount, dataLen, nowMs].every(Number.isInteger)
                    || type < 0 || type > 0xff || dataLen < 0) {
                    fail(lineNo, "malformed feed fields");
                    return;
                }

                const data = fragmentBytes(fragIndex, dataLen);
                if (fragIndex === 0) expected = [];

                // fragIndex 0 restarts the buffer, so its baseline is zero.
                const before = fragIndex === 0 ? 0 : reassembler.messageSize();
                const result = reassembler.push(
                    { type, fragIndex, fragCount, data },
                    nowMs
                );

                // A duplicate repeats bytes already buffered; appending them
                // would misalign the offset check below.
                if (result.status === "complete"
                    || (result.status === "need-more"
                        && reassembler.messageSize() === before + data.length)) {
                    expected.push(...data);
                }

                if (want === "need-more") {
                    if (result.status !== "need-more") {
                        fail(lineNo, `expected need-more, got ${result.status}`);
                    } else if (!reassembler.isActive()) {
                        fail(lineNo, "need-more left the reassembler inactive");
                    }
                    return;
                }

                if (want === "error") {
                    if (result.status !== "error") {
                        fail(lineNo, `expected error, got ${result.status}`);
                    } else if (reassembler.isActive()) {
                        fail(lineNo, "error did not release the partial message");
                    }
                    expected = [];
                    return;
                }

                if (want.startsWith("complete:")) {
                    const wantBytes = Number(want.slice("complete:".length));
                    if (!Number.isInteger(wantBytes)) {
                        fail(lineNo, `malformed expectation ${want}`);
                        return;
                    }
                    if (result.status !== "complete") {
                        fail(lineNo, `expected complete, got ${result.status}`);
                    } else if (reassembler.isActive()) {
                        fail(lineNo, "complete left the reassembler active");
                    } else if (result.message.data.length !== wantBytes
                        || expected.length !== wantBytes
                        || result.message.data.some((byte, i) => byte !== expected[i])) {
                        fail(lineNo, "completed message differs from the accepted fragments");
                    }
                    expected = [];
                    return;
                }

                fail(lineNo, `unknown expectation ${want}`);
                return;
            }

            if (op === "poll") {
                if (parts.length !== 3) {
                    fail(lineNo, "malformed poll line");
                    return;
                }
                const nowMs = Number(parts[1]);
                const want = Number(parts[2]);
                if (!Number.isInteger(nowMs) || (want !== 0 && want !== 1)) {
                    fail(lineNo, "malformed poll fields");
                    return;
                }
                const released = reassembler.poll(nowMs);
                if (released !== (want === 1)) {
                    fail(lineNo, released ? "poll released, expected retained"
                        : "poll retained, expected released");
                }
                if (released) expected = [];
                return;
            }

            fail(lineNo, `unknown operation ${op}`);
        });

        expect(failures).toEqual([]);
    });
});
