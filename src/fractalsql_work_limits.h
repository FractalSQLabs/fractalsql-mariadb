/* src/fractalsql_work_limits.h
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: 2026 Daniel Gardiner d/b/a FractalSQLabs
 *
 * The process-wide work limits the host sets from the environment
 * (FRACTALSQL_SEARCH_WORK_LIMIT and friends). The engine holds them
 * process-wide and reads them without a lock, so they are applied once, when
 * the library is loaded, and every client of the process shares the result.
 *
 * The load-time hook differs by platform:
 *
 *   POSIX  -- an ELF constructor (src/fractalsql.c) runs at load time.
 *   Windows -- the daemon is an EXE (fractalsqld.exe), and an EXE has no
 *              DllMain: the CRT's EXE entry point never calls one. MSVC's
 *              init_seg pragma is ignored by the C compiler anyway (warning
 *              C4157). So on Windows the daemon calls this explicitly from
 *              main() -- the same once-per-process point.
 *
 * Only the Windows build needs the declaration; the POSIX constructor is
 * file-static in src/fractalsql.c and no other translation unit sees it.
 */

#ifndef FRACTALSQL_WORK_LIMITS_H
#define FRACTALSQL_WORK_LIMITS_H

#ifdef _WIN32
void fsql_apply_work_limits(void);
#endif

#endif /* FRACTALSQL_WORK_LIMITS_H */
