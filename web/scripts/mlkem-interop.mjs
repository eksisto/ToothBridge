// C <-> TypeScript ML-KEM-768 interoperability check.
//
// Run from web/ with the C CLI built by tools/test_mlkem_interop.sh:
//     node scripts/mlkem-interop.mjs /path/to/mlkem_cli
//
// Deterministic keygen (64-byte seed) and encaps (32-byte message) must match
// byte-for-byte across implementations; decapsulation is checked in both
// directions with random messages as well.

import { execFileSync } from "node:child_process";
import { ml_kem768 } from "@noble/post-quantum/ml-kem.js";

const cli = process.argv[2];
if (!cli) {
    console.error("usage: node scripts/mlkem-interop.mjs <mlkem_cli>");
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

const toHex = (bytes) => Buffer.from(bytes).toString("hex");
const fromHex = (hex) => Uint8Array.from(Buffer.from(hex, "hex"));
const eq = (a, b) => toHex(a) === toHex(b);

let failures = 0;
function check(cond, what) {
    if (cond) {
        console.log(`PASS ${what}`);
    } else {
        failures++;
        console.error(`FAIL ${what}`);
    }
}

const seed = Uint8Array.from({ length: 64 }, (_, i) => i);
const message = Uint8Array.from({ length: 32 }, (_, i) => 0x80 + i);

// 1. Deterministic keygen: same seed -> same pk/sk.
const cKeys = run("keygen", toHex(seed));
const nKeys = ml_kem768.keygen(seed);
check(eq(fromHex(cKeys.pk), nKeys.publicKey), "keygen(seed): public key matches C");
check(eq(fromHex(cKeys.sk), nKeys.secretKey), "keygen(seed): secret key matches C");

// 2. Deterministic encaps: same pk + message -> same ct/ss.
const cEnc = run("encaps", cKeys.pk, toHex(message));
const nEnc = ml_kem768.encapsulate(fromHex(cKeys.pk), message);
check(eq(fromHex(cEnc.ct), nEnc.cipherText), "encaps(seed): ciphertext matches C");
check(eq(fromHex(cEnc.ss), nEnc.sharedSecret), "encaps(seed): shared secret matches C");

// 3. Each side decapsulates the other side's ciphertext.
const nDec = ml_kem768.decapsulate(fromHex(cEnc.ct), fromHex(cKeys.sk));
check(eq(nDec, fromHex(cEnc.ss)), "noble decapsulates C ciphertext");

const cDec = run("decaps", toHex(nEnc.cipherText), cKeys.sk);
check(cDec.ss === toHex(nEnc.sharedSecret), "C decapsulates noble ciphertext");

// 4. Random noble encapsulation into the C keypair.
const randomMessage = crypto.getRandomValues(new Uint8Array(32));
const nRandom = ml_kem768.encapsulate(fromHex(cKeys.pk), randomMessage);
const cRandom = run("decaps", toHex(nRandom.cipherText), cKeys.sk);
check(cRandom.ss === toHex(nRandom.sharedSecret), "C decapsulates random noble ciphertext");

if (failures !== 0) {
    console.error(`ML-KEM-768 C<->TS interop: FAILED (${failures})`);
    process.exit(1);
}
console.log("ML-KEM-768 C<->TS interop: PASS");
