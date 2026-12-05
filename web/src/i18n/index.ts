/**
 * i18n/index.ts - i18next setup for ToothBridge
 *
 * Language resolution order:
 *   1. User override persisted in localStorage ("toothpaste.language")
 *   2. navigator.language ("zh-*" -> zh-CN, anything else -> en)
 *   3. Fallback: en
 */
import i18n from "i18next";
import { initReactI18next } from "react-i18next";
import en from "../locales/en/translation.json";
import zhCN from "../locales/zh-CN/translation.json";

export const STORAGE_KEY = "toothpaste.language";
export const SUPPORTED_LANGUAGES = ["en", "zh-CN"] as const;
export type SupportedLanguage = (typeof SUPPORTED_LANGUAGES)[number];

function detectLanguage(): SupportedLanguage {
    try {
        const stored = localStorage.getItem(STORAGE_KEY);
        if (stored && (SUPPORTED_LANGUAGES as readonly string[]).includes(stored)) {
            return stored as SupportedLanguage;
        }
    } catch {
        // localStorage unavailable; fall through to navigator detection
    }
    return navigator.language?.toLowerCase().startsWith("zh") ? "zh-CN" : "en";
}

export function persistLanguage(language: SupportedLanguage) {
    try {
        localStorage.setItem(STORAGE_KEY, language);
    } catch {
        // Best-effort persistence; current session still uses the new language
    }
    document.documentElement.lang = language;
}

i18n.use(initReactI18next).init({
    resources: {
        en: { translation: en },
        "zh-CN": { translation: zhCN },
    },
    lng: detectLanguage(),
    fallbackLng: "en",
    interpolation: { escapeValue: false },
    returnEmptyString: false,
});

persistLanguage(detectLanguage());

export default i18n;
