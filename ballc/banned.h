#ifndef BANNED_H
#define BANNED_H

/*
 * This header lists functions that have been banned from our code base,
 * because they're too easy to misuse, non-reentrant, prone to buffer/integer
 * overflows, vulnerable to format-string or race attacks, or otherwise
 * complicate audits. Including this header after all system headers turns
 * them into compile-time errors.
 */

#define BANNED(func) sorry_##func##_is_a_banned_function

/* =========================================================================
 * 1. UNBOUNDED / NON-NULL-TERMINATING / ERROR-PRONE STRING FUNCTIONS
 * ========================================================================= */
#undef strcpy
#define strcpy(x, y) BANNED(strcpy)
#undef stpcpy
#define stpcpy(x, y) BANNED(stpcpy)
#undef wcscpy
#define wcscpy(x, y) BANNED(wcscpy)
#undef wcpcpy
#define wcpcpy(x, y) BANNED(wcpcpy)

#undef strcat
#define strcat(x, y) BANNED(strcat)
#undef wcscat
#define wcscat(x, y) BANNED(wcscat)

/* strncpy/strncat fail to null-terminate or miscalculate remaining bounds */
#undef strncpy
#define strncpy(x, y, n) BANNED(strncpy)
#undef stpncpy
#define stpncpy(x, y, n) BANNED(stpncpy)
#undef wcsncpy
#define wcsncpy(x, y, n) BANNED(wcsncpy)
#undef wcpncpy
#define wcpncpy(x, y, n) BANNED(wcpncpy)

#undef strncat
#define strncat(x, y, n) BANNED(strncat)
#undef wcsncat
#define wcsncat(x, y, n) BANNED(wcsncat)

/* Mutates input string in-place and uses static state (strtok) */
#undef strtok
#define strtok(x, y) BANNED(strtok)
#undef strtok_r
#define strtok_r(x, y, z) BANNED(strtok_r)
#undef wcstok
#define wcstok(x, y, z) BANNED(wcstok)

/* Unbounded or non-thread-safe string error/duplication helpers */
#undef strerror
#define strerror(err) BANNED(strerror)
#undef strsignal
#define strsignal(sig) BANNED(strsignal)

/* =========================================================================
 * 2. UNBOUNDED / FORMAT-STRING-PRONE FORMATTED OUTPUT (PRINTF FAMILY)
 * ========================================================================= */
#undef printf
#define printf(...) BANNED(printf)
#undef vprintf
#define vprintf(...) BANNED(vprintf)
#undef wprintf
#define wprintf(...) BANNED(wprintf)
#undef vwprintf
#define vwprintf(...) BANNED(vwprintf)

#undef fprintf
#define fprintf(...) BANNED(fprintf)
#undef vfprintf
#define vfprintf(...) BANNED(vfprintf)
#undef fwprintf
#define fwprintf(...) BANNED(fwprintf)
#undef vfwprintf
#define vfwprintf(...) BANNED(vfwprintf)

#undef sprintf
#define sprintf(...) BANNED(sprintf)
#undef vsprintf
#define vsprintf(...) BANNED(vsprintf)
#undef swprintf
#define swprintf(...) BANNED(swprintf)
#undef vswprintf
#define vswprintf(...) BANNED(vswprintf)

#undef dprintf
#define dprintf(...) BANNED(dprintf)
#undef vdprintf
#define vdprintf(...) BANNED(vdprintf)

/* =========================================================================
 * 3. UNBOUNDED / UNSAFE INPUT & SCANF FAMILY
 * ========================================================================= */
#undef gets
#define gets(s) BANNED(gets)
#undef getws
#define getws(s) BANNED(getws)

#undef scanf
#define scanf(...) BANNED(scanf)
#undef vscanf
#define vscanf(...) BANNED(vscanf)
#undef wscanf
#define wscanf(...) BANNED(wscanf)
#undef vwscanf
#define vwscanf(...) BANNED(vwscanf)

#undef fscanf
#define fscanf(...) BANNED(fscanf)
#undef vfscanf
#define vfscanf(...) BANNED(vfscanf)
#undef fwscanf
#define fwscanf(...) BANNED(fwscanf)
#undef vfwscanf
#define vfwscanf(...) BANNED(vfwscanf)

#undef sscanf
#define sscanf(...) BANNED(sscanf)
#undef vsscanf
#define vsscanf(...) BANNED(vsscanf)
#undef swscanf
#define swscanf(...) BANNED(swscanf)
#undef vswscanf
#define vswscanf(...) BANNED(vswscanf)

/* Static internal buffer / deprecated password input */
#undef getpass
#define getpass(prompt) BANNED(getpass)
#undef cuserid
#define cuserid(s) BANNED(cuserid)

/* =========================================================================
 * 4. UNDEFINED-BEHAVIOR NUMERIC PARSING (ATO* FAMILY)
 * ========================================================================= */
#undef atoi
#define atoi(s) BANNED(atoi)
#undef atol
#define atol(s) BANNED(atol)
#undef atoll
#define atoll(s) BANNED(atoll)
#undef atof
#define atof(s) BANNED(atof)
#undef wtoi
#define wtoi(s) BANNED(wtoi)
#undef wtol
#define wtol(s) BANNED(wtol)
#undef wtoll
#define wtoll(s) BANNED(wtoll)
#undef wtof
#define wtof(s) BANNED(wtof)

/* =========================================================================
 * 5. RAW / LEGACY MEMORY OPERATIONS
 * ========================================================================= */
#undef memcpy
#define memcpy(...) BANNED(memcpy)
#undef wmemcpy
#define wmemcpy(...) BANNED(wmemcpy)
#undef memmove
#define memmove(...) BANNED(memmove)
#undef wmemmove
#define wmemmove(...) BANNED(wmemmove)
#undef memset
#define memset(...) BANNED(memset)
#undef wmemset
#define wmemset(...) BANNED(wmemset)
#undef mempcpy
#define mempcpy(...) BANNED(mempcpy)
#undef wmempcpy
#define wmempcpy(...) BANNED(wmempcpy)
#undef memccpy
#define memccpy(...) BANNED(memccpy)

/* Obsolete BSD memory functions */
#undef bcopy
#define bcopy(src, dst, n) BANNED(bcopy)
#undef bzero
#define bzero(s, n) BANNED(bzero)
#undef bcmp
#define bcmp(s1, s2, n) BANNED(bcmp)
#undef index
#define index(s, c) BANNED(index)
#undef rindex
#define rindex(s, c) BANNED(rindex)

/* Unbounded stack allocation (stack-clash / overflow risk) */
#undef alloca
#define alloca(size) BANNED(alloca)
#undef __builtin_alloca
#define __builtin_alloca(size) BANNED(__builtin_alloca)

/* =========================================================================
 * 6. NON-REENTRANT & BUFFER-OVERFLOW-PRONE TIME FUNCTIONS
 * ========================================================================= */
#undef gmtime
#define gmtime(t) BANNED(gmtime)
#undef localtime
#define localtime(t) BANNED(localtime)
#undef ctime
#define ctime(t) BANNED(ctime)
#undef ctime_r
#define ctime_r(t, buf) BANNED(ctime_r)
#undef asctime
#define asctime(t) BANNED(asctime)
#undef asctime_r
#define asctime_r(t, buf) BANNED(asctime_r)

/* =========================================================================
 * 7. INSECURE TEMPORARY FILES & PATH / TOCTOU RACE FUNCTIONS
 * ========================================================================= */
#undef mktemp
#define mktemp(x) BANNED(mktemp)
#undef tmpnam
#define tmpnam(s) BANNED(tmpnam)
#undef tmpnam_r
#define tmpnam_r(s) BANNED(tmpnam_r)
#undef tempnam
#define tempnam(dir, pfx) BANNED(tempnam)

/* Fixed-buffer / unsafe path resolution */
#undef realpath
#define realpath(path, resolved) BANNED(realpath)
#undef getwd
#define getwd(buf) BANNED(getwd)

/* =========================================================================
 * 8. COMMAND INJECTION & UNSAFE ENVIRONMENT FUNCTIONS
 * ========================================================================= */
#undef system
#define system(cmd) BANNED(system)
#undef popen
#define popen(cmd, type) BANNED(popen)
#undef execlp
#define execlp(...) BANNED(execlp)
#undef execvp
#define execvp(...) BANNED(execvp)
#undef execvpe
#define execvpe(...) BANNED(execvpe)

/* Environment mutation / pointer invalidation races */
#undef putenv
#define putenv(s) BANNED(putenv)
#undef setenv
#define setenv(n, v, o) BANNED(setenv)
#undef unsetenv
#define unsetenv(n) BANNED(unsetenv)
#undef clearenv
#define clearenv() BANNED(clearenv)

/* =========================================================================
 * 9. WEAK / PREDICTABLE PSEUDO-RANDOM NUMBER GENERATORS
 * ========================================================================= */
#undef rand
#define rand() BANNED(rand)
#undef rand_r
#define rand_r(seed) BANNED(rand_r)
#undef srand
#define srand(seed) BANNED(srand)

#undef random
#define random() BANNED(random)
#undef srandom
#define srandom(seed) BANNED(srandom)
#undef initstate
#define initstate(...) BANNED(initstate)
#undef setstate
#define setstate(state) BANNED(setstate)

#undef drand48
#define drand48() BANNED(drand48)
#undef erand48
#define erand48(xsubi) BANNED(erand48)
#undef lrand48
#define lrand48() BANNED(lrand48)
#undef nrand48
#define nrand48(xsubi) BANNED(nrand48)
#undef mrand48
#define mrand48() BANNED(mrand48)
#undef jrand48
#define jrand48(xsubi) BANNED(jrand48)
#undef srand48
#define srand48(seedval) BANNED(srand48)
#undef seed48
#define seed48(seed16v) BANNED(seed48)
#undef lcong48
#define lcong48(param) BANNED(lcong48)

/* =========================================================================
 * 10. NON-REENTRANT / OBSOLETE SYSTEM, USER & NETWORK LOOKUPS
 * ========================================================================= */
#undef getlogin
#define getlogin() BANNED(getlogin)
#undef ttyname
#define ttyname(fd) BANNED(ttyname)
#undef ptsname
#define ptsname(fd) BANNED(ptsname)

#undef getpwent
#define getpwent() BANNED(getpwent)
#undef getpwnam
#define getpwnam(name) BANNED(getpwnam)
#undef getpwuid
#define getpwuid(uid) BANNED(getpwuid)

#undef getgrent
#define getgrent() BANNED(getgrent)
#undef getgrnam
#define getgrnam(name) BANNED(getgrnam)
#undef getgrgid
#define getgrgid(gid) BANNED(getgrgid)

/* Obsolete / non-reentrant IPv4-only DNS lookups (use getaddrinfo/getnameinfo) */
#undef gethostbyname
#define gethostbyname(name) BANNED(gethostbyname)
#undef gethostbyname2
#define gethostbyname2(name, af) BANNED(gethostbyname2)
#undef gethostbyaddr
#define gethostbyaddr(addr, len, type) BANNED(gethostbyaddr)
#undef getservbyname
#define getservbyname(name, proto) BANNED(getservbyname)
#undef getservbyport
#define getservbyport(port, proto) BANNED(getservbyport)
#undef inet_ntoa
#define inet_ntoa(in) BANNED(inet_ntoa)
#undef inet_addr
#define inet_addr(cp) BANNED(inet_addr)

/* =========================================================================
 * 11. NON-LOCAL JUMPS, LEGACY SIGNALS & DANGEROUS CRYPTO / ENCODING
 * ========================================================================= */
#undef setjmp
#define setjmp(env) BANNED(setjmp)
#undef longjmp
#define longjmp(env, val) BANNED(longjmp)
#undef _setjmp
#define _setjmp(env) BANNED(_setjmp)
#undef _longjmp
#define _longjmp(env, val) BANNED(_longjmp)
#undef sigsetjmp
#define sigsetjmp(env, savesigs) BANNED(sigsetjmp)
#undef siglongjmp
#define siglongjmp(env, val) BANNED(siglongjmp)

/* Unreliable signal semantics (use sigaction instead) */
#undef signal
#define signal(sig, func) BANNED(signal)

/* Broken / obsolete DES encryption APIs in POSIX */
#undef crypt
#define crypt(key, salt) BANNED(crypt)
#undef encrypt
#define encrypt(block, edflag) BANNED(encrypt)
#undef setkey
#define setkey(key) BANNED(setkey)

#endif /* BANNED_H */
