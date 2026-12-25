// Shared color configuration - single source of truth for which palette names
// exist and how Tailwind resolves them.
//
// The values themselves live in styles/index.css, once per theme, because both
// themes ship in the same stylesheet and a switch is one data-theme attribute
// on <html>. Each variable holds space-separated RGB channels so Tailwind can
// still append an opacity modifier: bg-ash/60 becomes
// rgb(var(--c-ash) / 0.6). Do not replace these with hex values; that would
// drop every alpha modifier in the UI.
//
// Names, not values, are the contract: adding a token means adding a
// --c-<name> line to both theme blocks in index.css and a row here.
export const appColors = {
    primary: 'rgb(var(--c-primary) / <alpha-value>)', // brand accent: buttons, focus, selection
    success: 'rgb(var(--c-success) / <alpha-value>)', // link ready / verified, success feedback
    secondary: 'rgb(var(--c-secondary) / <alpha-value>)', // error, key mismatch, destructive actions
    text: 'rgb(var(--c-text) / <alpha-value>)',
    background: 'rgb(var(--c-background) / <alpha-value>)', // app well behind the panels
    ink: 'rgb(var(--c-ink) / <alpha-value>)', // panel surface
    face: 'rgb(var(--c-face) / <alpha-value>)', // panel header rails, raised chrome
    well: 'rgb(var(--c-well) / <alpha-value>)', // inset surfaces (scope screen, editor bed)
    ash: 'rgb(var(--c-ash) / <alpha-value>)', // borders, hover fills
    orange: 'rgb(var(--c-orange) / <alpha-value>)', // attention, pairing required
    dust: 'rgb(var(--c-dust) / <alpha-value>)', // secondary text, disabled icons
    blueish: 'rgb(var(--c-blueish) / <alpha-value>)', // verifying, scanning
    graphite: 'rgb(var(--c-graphite) / <alpha-value>)', // strong borders, disabled text
} as const;
