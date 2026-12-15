// tailwind.config.js
import { mtConfig } from "@material-tailwind/react";
import { appColors } from "./src/styles/colors.ts";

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
        sans: ['"JetBrains Mono"', 'ui-monospace', 'SFMono-Regular', 'Menlo', 'Consolas', 'monospace'],
        header: ['"JetBrains Mono"', 'ui-monospace', 'SFMono-Regular', 'Menlo', 'Consolas', 'monospace'],
        body: ['"JetBrains Mono"', 'ui-monospace', 'SFMono-Regular', 'Menlo', 'Consolas', 'monospace'],
        // Latin display face for the wordmark, page titles and readouts. CJK
        // glyphs fall through to the system face, which keeps Chinese titles
        // readable instead of shipping a multi-megabyte CJK webfont.
        display: ['"Chakra Petch"', '"JetBrains Mono"', 'ui-sans-serif', 'system-ui', 'sans-serif'],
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
        linkPulse: 'linkPulse 2.4s cubic-bezier(0.4, 0, 0.2, 1) infinite',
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
