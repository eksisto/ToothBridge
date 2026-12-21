import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { readFileSync } from "node:fs";
import {
    DEFAULT_THEME,
    THEME_STORAGE_KEY,
    channelsToCssRgb,
    isTheme,
    readStoredTheme,
} from "./ThemeContext";

// The stored value is the only state that survives a restart, so the rules that
// turn it into a theme are what the boot script in index.html has to agree with.
const store = new Map<string, string>();

beforeEach(() => {
    store.clear();
    vi.stubGlobal("localStorage", {
        getItem: (key: string) => store.get(key) ?? null,
        setItem: (key: string, value: string) => void store.set(key, value),
    });
});

afterEach(() => {
    vi.unstubAllGlobals();
});

describe("isTheme", () => {
    it("accepts the two themes the stylesheet defines", () => {
        expect(isTheme("dark")).toBe(true);
        expect(isTheme("light")).toBe(true);
    });

    it("rejects anything else", () => {
        for (const value of [null, undefined, "", "Dark", "system", 0]) {
            expect(isTheme(value)).toBe(false);
        }
    });
});

describe("readStoredTheme", () => {
    it("defaults to the dark instrument when nothing is stored", () => {
        expect(DEFAULT_THEME).toBe("dark");
        expect(readStoredTheme()).toBe("dark");
    });

    it("returns the remembered choice", () => {
        store.set(THEME_STORAGE_KEY, "light");
        expect(readStoredTheme()).toBe("light");
    });

    it("ignores a value it cannot apply", () => {
        store.set(THEME_STORAGE_KEY, "sepia");
        expect(readStoredTheme()).toBe(DEFAULT_THEME);
    });

    it("keeps the default when storage is blocked", () => {
        vi.stubGlobal("localStorage", {
            getItem: () => {
                throw new Error("storage disabled");
            },
        });
        expect(readStoredTheme()).toBe(DEFAULT_THEME);
    });
});

describe("channelsToCssRgb", () => {
    // theme-color needs a finished colour; the tokens hold channels so Tailwind
    // can append opacity. This is the adapter between the two.
    it("formats the token the way a meta tag needs it", () => {
        expect(channelsToCssRgb("11 14 18")).toBe("rgb(11, 14, 18)");
        expect(channelsToCssRgb("231 235 240")).toBe("rgb(231, 235, 240)");
    });

    it("tolerates the whitespace a computed custom property carries", () => {
        expect(channelsToCssRgb("  11  14\t18\n")).toBe("rgb(11, 14, 18)");
    });

    it("refuses anything that is not three channel values", () => {
        for (const value of ["", "11 14", "11 14 18 255", "#0B0E12", "a b c", "256 0 0"]) {
            expect(channelsToCssRgb(value)).toBeNull();
        }
    });
});

// The files below are the contract the runtime hands to the browser before any
// module loads, so they can only be checked by reading them.
const html = readFileSync(new URL("../../index.html", import.meta.url), "utf8");
const css = stripComments(readFileSync(new URL("../styles/index.css", import.meta.url), "utf8"));
const colorsSource = stripComments(readFileSync(new URL("../styles/colors.ts", import.meta.url), "utf8"));

const DARK_BLOCK = /^:root:not\(\[data-theme="light"\]\)\s*,\s*\[data-theme="dark"\]\s*\{/m;
const LIGHT_BLOCK = /^\[data-theme="light"\]\s*\{/m;
const darkTokens = tokenBlock(css, DARK_BLOCK);
const lightTokens = tokenBlock(css, LIGHT_BLOCK);

describe("index.html boot script", () => {
    // Kept inline so the stored theme paints before the first frame. That means
    // the key and the light branch are duplicated; this test is the link.
    it("reads the same storage key the context does", () => {
        const key = THEME_STORAGE_KEY.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
        expect(html).toMatch(new RegExp(`localStorage\\.getItem\\(\\s*['"]${key}['"]\\s*\\)`));
    });

    it("applies the non-default theme only", () => {
        expect(html).toMatch(/setAttribute\(\s*['"]data-theme['"]\s*,\s*['"]light['"]\s*\)/);
        expect(html).not.toMatch(/setAttribute\(\s*['"]data-theme['"]\s*,\s*['"]dark['"]\s*\)/);
    });

    it("carries the light background into the browser chrome", () => {
        // The runtime corrects theme-color on mount; a light-theme user would
        // otherwise sit on dark chrome until then.
        expect(html).toContain(`'${channelsToHex(lightTokens.get("--c-background") ?? "")}'`);
    });
});

describe("theme token blocks", () => {
    it("declare the same keys, so no token can exist in one theme only", () => {
        expect([...lightTokens.keys()].sort()).toEqual([...darkTokens.keys()].sort());
    });

    it("keep every --c-* token mapped in styles/colors.ts", () => {
        // A token without a colors.ts row has no Tailwind class, and a row
        // without a token renders as an invisible colour.
        const declared = [...darkTokens.keys()].filter((key) => key.startsWith("--c-")).map((key) => key.slice(4));
        const mapped = [...colorsSource.matchAll(/var\(--c-([\w-]+)\)/g)].map((match) => match[1]);
        expect([...new Set(mapped)].sort()).toEqual(declared.sort());
    });

    it("parses cleanly, so the two checks above are not vacuous", () => {
        // A reader that silently returned an empty block would let parity and
        // the colors.ts mapping pass without inspecting anything.
        expect(darkTokens.size).toBeGreaterThan(10);
        expect(darkTokens.get("--c-background")).toBe("11 14 18");
        expect(lightTokens.get("--c-background")).toBe("222 228 236");
    });
});

describe("brand mark", () => {
    // The mark is rasterised into the desktop icons and inlined as a CSS mask,
    // so a malformed file only shows up as a logo that silently disappears.
    // `--` is illegal inside an XML comment, and this file's comment names CSS
    // custom properties.
    const svg = readFileSync(new URL("../assets/ToothBrush.svg", import.meta.url), "utf8");

    it("keeps its shape and a legal XML comment", () => {
        expect(svg.trimStart().startsWith("<svg")).toBe(true);
        expect(svg.trimEnd().endsWith("</svg>")).toBe(true);
        for (const comment of svg.matchAll(/<!--([\s\S]*?)-->/g)) {
            expect(comment[1]).not.toContain("--");
        }
    });
});

function stripComments(source: string): string {
    return source.replace(/\/\*[\s\S]*?\*\//g, "").replace(/^\s*\/\/.*$/gm, "");
}

/** Reads the custom properties of the block whose selector matches `selector`. */
function tokenBlock(source: string, selector: RegExp): Map<string, string> {
    const match = selector.exec(source);
    if (!match) throw new Error(`index.css no longer has a block for ${selector}`);
    const open = match.index + match[0].length - 1;
    const close = source.indexOf("\n}", open);
    if (close < 0) throw new Error(`unterminated block for ${selector}`);
    const tokens = new Map<string, string>();
    for (const match of source.slice(open + 1, close).matchAll(/(--[\w-]+)\s*:\s*([^;]+);/g)) {
        tokens.set(match[1], match[2].trim());
    }
    return tokens;
}

function channelsToHex(channels: string): string {
    const parts = channels.trim().split(/\s+/);
    if (parts.length !== 3) throw new Error(`expected three channels, got "${channels}"`);
    return "#" + parts.map((part) => Number(part).toString(16).padStart(2, "0")).join("").toUpperCase();
}
