// C <-> TypeScript interoperability check for suite 2 (ML-KEM-1024 and
// ML-DSA-65). Run from web/ with the CLI built by tools/test_pq_interop.sh:
//
//     node scripts/pqc-interop.mjs /path/to/pqc_cli

import { execFileSync } from "node:child_process";
import { ml_dsa65 } from "@noble/post-quantum/ml-dsa.js";
import { ml_kem1024 } from "@noble/post-quantum/ml-kem.js";

const cli = process.argv[2];
if (!cli) {
    console.error("usage: node scripts/pqc-interop.mjs <pqc_cli>");
    process.exit(2);
}

function run(...args) {
    const out = execFileSync(cli, args, { encoding: "utf8" });
    const fields = {};
    for (const line of out.trim().split("\n")) {
        const eq = line.indexOf("=");
        if (eq > 0) fields[line.slice(0, eq)] = line.slice(eq + 1);
    }
    return fields;
}

const hex = (bytes) => Buffer.from(bytes).toString("hex");
const unhex = (s) => Uint8Array.from(Buffer.from(s, "hex"));
const eq = (a, b) => hex(a) === hex(b);
const encoder = new TextEncoder();

let failures = 0;
function check(cond, what) {
    if (cond) {
        console.log(`PASS ${what}`);
    } else {
        failures++;
        console.error(`FAIL ${what}`);
    }
}

// --- ML-KEM-1024 ---
const kemSeed = Uint8Array.from({ length: 64 }, (_, i) => i);
const kemMsg = Uint8Array.from({ length: 32 }, (_, i) => 0x80 + i);

const cKem = run("kem-keygen", hex(kemSeed));
const nKem = ml_kem1024.keygen(kemSeed);
check(eq(unhex(cKem.pk), nKem.publicKey), "ML-KEM-1024 keygen: public key matches C");
check(eq(unhex(cKem.sk), nKem.secretKey), "ML-KEM-1024 keygen: secret key matches C");

const cEnc = run("kem-encaps", cKem.pk, hex(kemMsg));
const nEnc = ml_kem1024.encapsulate(unhex(cKem.pk), kemMsg);
check(eq(unhex(cEnc.ct), nEnc.cipherText), "ML-KEM-1024 encaps: ciphertext matches C");
check(eq(unhex(cEnc.ss), nEnc.sharedSecret), "ML-KEM-1024 encaps: secret matches C");

check(eq(ml_kem1024.decapsulate(unhex(cEnc.ct), unhex(cKem.sk)), unhex(cEnc.ss)),
    "ML-KEM-1024: noble decapsulates C ciphertext");
check(run("kem-decaps", hex(nEnc.cipherText), cKem.sk).ss === hex(nEnc.sharedSecret),
    "ML-KEM-1024: C decapsulates noble ciphertext");

// --- ML-DSA-65 ---
const dsaSeed = Uint8Array.from({ length: 32 }, (_, i) => i * 3 & 0xff);
const message = encoder.encode("toothpaste-v3 interop vector");

const cDsa = run("dsa-keygen", hex(dsaSeed));
const nDsa = ml_dsa65.keygen(dsaSeed);
check(eq(unhex(cDsa.pk), nDsa.publicKey), "ML-DSA-65 keygen: public key matches C");

const cSig = unhex(run("dsa-sign", cDsa.sk, hex(message)).sig);
check(ml_dsa65.verify(cSig, message, unhex(cDsa.pk)), "ML-DSA-65: noble verifies C signature");

const nSig = ml_dsa65.sign(message, nDsa.secretKey);
check(run("dsa-verify", cDsa.pk, hex(message), hex(nSig)).ok === "1",
    "ML-DSA-65: C verifies noble signature");

const tampered = new Uint8Array(message);
tampered[0] ^= 1;
check(run("dsa-verify", cDsa.pk, hex(tampered), hex(nSig)).ok === "0",
    "ML-DSA-65: C rejects a signature over a modified message");
check(!ml_dsa65.verify(nSig, tampered, unhex(cDsa.pk)),
    "ML-DSA-65: noble rejects a signature over a modified message");

if (failures !== 0) {
    console.error(`Suite-2 C<->TS interop: FAILED (${failures})`);
    process.exit(1);
}
console.log("Suite-2 C<->TS interop: PASS");
