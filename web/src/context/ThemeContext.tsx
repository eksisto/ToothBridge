/**
 * context/ThemeContext.tsx
 *
 * Light/dark theme for the client UI. The themes themselves are pure CSS
 * (styles/index.css declares one token block per theme), so this context only
 * decides which block applies and remembers the choice.
 */

import { createContext, useCallback, useContext, useLayoutEffect, useMemo, useState } from 'react';
import type { ReactNode } from 'react';

export type Theme = 'dark' | 'light';

export interface ThemeContextValue {
    theme: Theme;
    toggleTheme: () => void;
}

// Dark is the product's instrument look, so an install that never picked a
// theme keeps it. Light is a remembered opt-in rather than a guess from the OS
// preference: a verified link should read the same on every machine.
export const DEFAULT_THEME: Theme = 'dark';

// Mirrored by the boot script in index.html, which paints the stored theme
// before the first frame (a light-theme user would otherwise see a dark flash
// on every load). Change both together.
export const THEME_STORAGE_KEY = 'toothpaste.theme';

export function isTheme(value: unknown): value is Theme {
    return value === 'dark' || value === 'light';
}

export function readStoredTheme(): Theme {
    try {
        const stored = localStorage.getItem(THEME_STORAGE_KEY);
        return isTheme(stored) ? stored : DEFAULT_THEME;
    } catch {
        // localStorage can be unavailable (private mode, storage disabled)
        return DEFAULT_THEME;
    }
}

// data-theme drives every colour in the app: index.css declares the token
// blocks and tailwind.config.js routes each palette name through them. It also
// sets color-scheme, which fixes native controls and scrollbars.
//
// The swap must paint in one frame. Dozens of surfaces in the UI carry Tailwind
// transition-colors, so without a guard the theme change becomes a partial fade
// in which only those surfaces move while everything else cuts instantly. The
// class below turns transitions off for exactly the frames the swap covers.

// theme-color takes a full colour, while the tokens hold bare RGB channels.
// Split out so the conversion is testable; returns null for anything that is
// not three channel values, and the caller then leaves the meta tag alone.
export function channelsToCssRgb(channels: string): string | null {
    const parts = channels.trim().split(/\s+/);
    const valid = parts.length === 3 && parts.every((part) => /^\d{1,3}$/.test(part) && Number(part) <= 255);
    return valid ? `rgb(${parts.join(', ')})` : null;
}

export function applyTheme(theme: Theme) {
    const root = document.documentElement;
    root.classList.add('theme-switching');
    root.dataset.theme = theme;

    // Browser / PWA chrome follows the app. Read the active background token
    // instead of duplicating its value here.
    const meta = document.querySelector('meta[name="theme-color"]');
    if (meta) {
        const rgb = channelsToCssRgb(getComputedStyle(root).getPropertyValue('--c-background'));
        if (rgb) meta.setAttribute('content', rgb);
    }

    // Two frames: the first paints the new tokens with transitions suppressed,
    // the second puts interactive transitions back.
    requestAnimationFrame(() => {
        requestAnimationFrame(() => root.classList.remove('theme-switching'));
    });
}

function persistTheme(theme: Theme) {
    try {
        localStorage.setItem(THEME_STORAGE_KEY, theme);
    } catch {
        // Best-effort: the current session keeps the new theme either way
    }
}

export const ThemeContext = createContext<ThemeContextValue | null>(null);

export const ThemeProvider = ({ children }: { children: ReactNode }) => {
    const [theme, setThemeState] = useState<Theme>(readStoredTheme);

    // index.html already applied the stored value before paint; this is the one
    // place that writes the attribute afterwards. A layout effect, not a
    // passive one: the toggle icon follows the render, so a later swap would
    // paint one frame of the new icon over the old colours.
    useLayoutEffect(() => {
        applyTheme(theme);
    }, [theme]);

    const toggleTheme = useCallback(() => {
        const next: Theme = theme === 'dark' ? 'light' : 'dark';
        persistTheme(next);
        setThemeState(next);
    }, [theme]);

    const value = useMemo(() => ({ theme, toggleTheme }), [theme, toggleTheme]);

    return <ThemeContext.Provider value={value}>{children}</ThemeContext.Provider>;
};

export function useTheme(): ThemeContextValue {
    const context = useContext(ThemeContext);
    if (!context) {
        throw new Error('useTheme must be used inside ThemeProvider');
    }
    return context;
}
