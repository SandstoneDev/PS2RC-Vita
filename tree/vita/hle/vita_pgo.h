/* vita_pgo.h - GCC profile-guided compilation (PGO) of the Vita build: the training run's counts, written at exit.
 *
 * A training build (converter --pgo generate) compiles its units with -fprofile-info-section=gcov_info; at the end of
 * the run vita_pgo_dump writes every unit's .gcda data into ONE file, which the converter splits again for the use
 * build (--pgo-use FILE). Every other build has no gcov_info section: vita_pgo_dump does nothing and returns 0.
 * New file, written for PS2RC-Vita.
 */
#ifndef VITA_PGO_H
#define VITA_PGO_H

/* writes path ("PGO1", then per unit: u32 name length, the .gcda path as compiled, u32 data length, the .gcda bytes;
   little-endian). Returns the number of units written, 0 when this is not a training build, < 0 on a write error.
   *bytes (may be NULL) gets the total .gcda bytes. */
int vita_pgo_dump(const char *path, unsigned long *bytes);

#endif
