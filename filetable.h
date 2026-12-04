#ifndef FILETABLE_H
#define FILETABLE_H
 
/*
 * Shared table of which files are open, and how, across ALL clients.
 * Every function here is thread-safe (one global mutex inside filetable.c).
 *
 * Rules enforced:
 *   - any number of readers, OR exactly one writer, never both.
 */
 
/* Try to claim access to `name` in mode 'R' or 'W'.
 * Returns 0 on success, or a protocol error code on conflict:
 *   13 = file is open for reading (can't open for writing)
 *   14 = file is open for writing (can't open for reading or writing)  */
int ft_acquire(const char *name, char mode);
 
/* Give back access previously granted by ft_acquire (same name, same mode). */
void ft_release(const char *name, char mode);
 
/* Status character for LI: 'r', 'w', or '-'. */
char ft_status(const char *name);
 
#endif