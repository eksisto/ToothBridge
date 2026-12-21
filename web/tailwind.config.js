// tailwind.config.js
import { mtConfig } from "@material-tailwind/react";
import { appColors } from "./src/styles/colors.ts";

// CJK sans fallbacks. The shipped webfonts are Latin subsets, so Chinese glyphs
// always resolve here. Keep this ahead of the generic family keyword: on
// Windows WebView2 maps generic `monospace` to SimSun (serif) for zh-CN, which
// turns monospace Chinese into a serif face. Listed OS-default first.
const cjkSans = [
  '"Microsoft YaHei"', // Windows
  '"PingFang SC"', // macOS
  '"Hiragino Sans GB"', // older macOS
  '"Noto Sans CJK SC"', // Linux (Noto CJK package)
  '"Noto Sans SC"', // Linux / Android
  '"Source Han Sans SC"', // Linux (Source Han OTF)
  '"WenQuanYi Micro Hei"', // Linux fallback
  '"WenQuanYi Zen Hei"',
];

const monoStack = [
  '"JetBrains Mono"',
  'ui-monospace',
  'SFMono-Regular',
  'Menlo',
  'Consolas',
  ...cjkSans,
  'monospace',
];

const displayStack = [
  '"Chakra Petch"',
  '"JetBrains Mono"',
  ...cjkSans,
  'ui-sans-serif',
  'system-ui',
  'sans-serif',
];

// Running prose and ordinary UI copy. The instrument identity lives in the
// display and mono faces; body text needs a quiet, legible sans, and CJK copy
// has to resolve to the OS face (no self-hosted CJK webfont). A system stack
// keeps the desktop app fully offline.
const proseStack = [
  '"Segoe UI"', // Windows
  '-apple-system', // macOS
  'BlinkMacSystemFont',
  'Roboto', // Android / Linux
  '"Helvetica Neue"',
  ...cjkSans,
  'ui-sans-serif',
  'system-ui',
  'sans-serif',
];

/** @type {import('tailwindcss').Config} */
export default {
  content: [
    "./index.html",
    "./src/**/*.{js,ts,jsx,tsx}",
    "./node_modules/@material-tailwind/react/**/*.{js,ts,jsx,tsx}",
  ],

  // Tailwind CSS Config
  theme: {
    extend: {
      // The desktop navbar fits all its labelled actions from this width up;
      // narrower desktop widths (xl and above) show the secondary actions as
      // icons so the in-flow row still fits between logo and link button.
      screens: {
        '3xl': '1800px',
      },
      fontFamily: {
        // Three real roles, not three names for one stack:
        // - display: Latin display face for the wordmark, titles and readouts
        // - header/mono: instrument labels, keycaps, logs, technical readouts
        // - sans/body: running prose and ordinary UI copy
        sans: proseStack,
        body: proseStack,
        header: monoStack,
        mono: monoStack,
        display: displayStack,
      },
      colors: {
        ...appColors,
      },
      boxShadow: {
        // Soft panel elevation for cards and floating chips. Per-theme, because
        // the dark inset highlight is invisible on white and the drop shadow has
        // to be much lighter there.
        panel: 'var(--panel-shadow)',
      },
      keyframes: {
        fadeout: {
          '0%': { opacity: '1' },
          '90%': { opacity: '1' },
          '100%': { opacity: '0' },
        },
        clickPing: {
          '0%': { transform: 'translate(-50%, -50%) scale(0.4)', opacity: '0.9' },
          '100%': { transform: 'translate(-50%, -50%) scale(2)', opacity: '0' },
        },
        // One packet travelling the link rail (capture console header). The
        // rail is the product's signature: YOU -> AES-256-GCM -> DEVICE.
        linkPulse: {
          '0%': { left: '0%', opacity: '0' },
          '12%': { opacity: '1' },
          '88%': { opacity: '1' },
          '100%': { left: '100%', opacity: '0' },
        },
        statusBreathe: {
          '0%, 100%': { opacity: '1' },
          '50%': { opacity: '0.45' },
        },
      },
      animation: {
        fadeout: 'fadeout linear forwards',
        clickPing: 'clickPing 450ms ease-out forwards',
        // One-shot packet crossing the link rail, fired per real send.
        linkPulseOnce: 'linkPulse 0.7s cubic-bezier(0.4, 0, 0.2, 1) both',
        statusBreathe: 'statusBreathe 1.6s ease-in-out infinite',
      },
    },
  },

  // Material Tailwind Config
  plugins: [
    function ({ addComponents }) {
      addComponents({
        '.whybox': {
          '@apply flex-1 border-2 rounded-lg bg-ink shadow-lg h-full p-2 md:p-3 flex flex-col items-center justify-center gap-4 md:gap-3': {}
        }
      })
    },
    mtConfig
  ]

};
