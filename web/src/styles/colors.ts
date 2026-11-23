// Shared color configuration - single source of truth.
// Neutrals are blue-toned ("instrument chassis") rather than pure black/gray;
// the four status colors below match the firmware's LED semantics and stay
// fixed across themes.
export const appColors = {
    primary: '#00A878', // link ready / verified
    secondary: '#DD4058', // error, key mismatch, destructive actions
    text: '#E7EDF4',
    background: '#0B0E12', // app well behind the panels
    ink: '#12161D', // panel surface
    face: '#151B24', // panel header rails, raised chrome
    well: '#0D1117', // inset surfaces (scope screen, editor bed)
    ash: '#242C36', // borders, hover fills
    orange: '#DE6240', // attention, pairing required
    dust: '#8B95A3', // secondary text, disabled icons
    blueish: '#6FA6FF', // verifying, scanning
    graphite: '#404B58', // strong borders, disabled text
};
