#ifndef PQCLEAN_COMMON_COMPAT_H
#define PQCLEAN_COMMON_COMPAT_H

/* Minimal compat.h for the vendored ML-KEM clean implementation.
 *
 * Upstream PQClean's compat.h includes <features.h> to detect old GCC
 * versions and defines AVX polyfills. ESP-IDF's newlib/picolibc toolchain
 * has no top-level <features.h>, and the clean implementation only needs
 * PQCLEAN_PREVENT_BRANCH_HACK, so this trimmed copy keeps the original
 * behaviour without the glibc include. See README.md in this component.
 */
#if defined(__GNUC__) || defined(__clang__)
#  define PQCLEAN_PREVENT_BRANCH_HACK(b) __asm__("" : "+r"(b) : /* no inputs */);
#else
#  define PQCLEAN_PREVENT_BRANCH_HACK(b)
#endif

#endif /* PQCLEAN_COMMON_COMPAT_H */
