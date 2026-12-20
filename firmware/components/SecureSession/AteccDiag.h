#ifndef ATECCDIAG_H
#define ATECCDIAG_H

// Read-only ATECC608B configuration-zone diagnostics for bring-up and
// incoming-chip checks. Only compiled in when CONFIG_TOOTHPASTE_ATECC_DIAG is
// set on a non-software build; otherwise this is an empty call.
void ateccRunBootDiagnostics();

#endif  // ATECCDIAG_H
