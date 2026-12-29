#ifndef SF_EXT2_HOST_H
#define SF_EXT2_HOST_H

#include <stdlib.h>

/* These are fixed commands for test-owned images under build/. */
#ifdef _WIN32
#define FS_HOST_PYTHON "python "
#define EXT2_QUIET " >NUL 2>&1"
static inline int ext2_have_fsck(void) { return system("where.exe /q e2fsck.exe") == 0; }
static inline int ext2_exit_code(int status) { return status; }
#else
#include <sys/wait.h>
#define FS_HOST_PYTHON "python3 "
#define EXT2_QUIET " >/dev/null 2>&1"
static inline int ext2_have_fsck(void) { return system("command -v e2fsck" EXT2_QUIET) == 0; }
static inline int ext2_exit_code(int status) {
    return status >= 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

#define EXT2_MKFS FS_HOST_PYTHON "tools/package/mkext2.py "
#define GPT_MKDISK FS_HOST_PYTHON "tools/package/mkdisk.py "

/* Evaluate system() exactly once. e2fsck can report a successful repair as 1. */
#define EXT2_FSCK(args) ext2_exit_code(system("e2fsck " args EXT2_QUIET))

#endif
