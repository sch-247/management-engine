#include <windows.h>
#include <stdio.h>
#include <stdarg.h>

#define ARM_NAME    L"Ctl"
#define LOG_NAME    L"Log"
#define VENDOR_GUID L"{7f1e2d3c-4b5a-6978-8c9d-0e1f2a3b4c5d}"

/* EFI variable attributes: non-volatile + boot-service + runtime access. The
 * driver reads this at boot, so it must be NV and visible to boot services. */
#define EFI_ATTR (0x00000001u | 0x00000002u | 0x00000004u)

#define ESC        "\x1b["
#define C_RESET    ESC "0m"
#define C_MSG      ESC "37m"        /* neutral grey message half            */
#define C_FRAME    ESC "93m"        /* banner frame: yellow                 */
#define RAIL       "\xE2\x94\x82"   /* U+2502 box drawings light vertical   */
#define R_TL "\xE2\x95\x94"         /* U+2554 double down-and-right         */
#define R_TR "\xE2\x95\x97"         /* U+2557 double down-and-left          */
#define R_BL "\xE2\x95\x9A"         /* U+255A double up-and-right           */
#define R_BR "\xE2\x95\x9D"         /* U+255D double up-and-left            */
#define R_H  "\xE2\x95\x90"         /* U+2550 double horizontal             */
#define R_V  "\xE2\x95\x91"         /* U+2551 double vertical               */

typedef enum {
    LvTrace = 0, LvStep, LvInfo, LvGood, LvWarn, LvFail, LvTx, LvRx, LvData
} LOG_LVL;

static const struct { const char *colour; const char *tag; } kLvl[] = {
    { ESC "90m", ".. " },   /* LvTrace  dark grey    */
    { ESC "96m", ">> " },   /* LvStep   light cyan   */
    { ESC "97m", " i " },   /* LvInfo   white        */
    { ESC "92m", "ok " },   /* LvGood   light green  */
    { ESC "93m", " ! " },   /* LvWarn   yellow       */
    { ESC "91m", " x " },   /* LvFail   light red    */
    { ESC "95m", "-> " },   /* LvTx     light magenta*/
    { ESC "94m", "<- " },   /* LvRx     light blue   */
    { ESC "37m", " = " }     /* LvData   light grey   */
};

static unsigned      g_seq;
static LARGE_INTEGER g_t0, g_freq;

/* Wake the Windows console: UTF-8 out for the box glyphs, and VT processing so
 * the ANSI colours land instead of printing as escape litter. */
static void ConsoleInit(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD  mode = 0;

    SetConsoleOutputCP(CP_UTF8);
    if (GetConsoleMode(h, &mode)) {
        SetConsoleMode(h, mode | 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */);
    }
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_t0);
}

/* Milliseconds since ConsoleInit, split whole-ms / microsecond remainder, to
 * mirror the driver's relative-time column. */
static void Stamp(unsigned *ms, unsigned *us)
{
    LARGE_INTEGER now;
    unsigned long long total_us;

    QueryPerformanceCounter(&now);
    if (g_freq.QuadPart == 0) { *ms = 0; *us = 0; return; }
    total_us = (unsigned long long)(now.QuadPart - g_t0.QuadPart) * 1000000ull
                 / (unsigned long long)g_freq.QuadPart;
    *ms = (unsigned)(total_us / 1000ull);
    *us = (unsigned)(total_us % 1000ull);
}

/* One trace line, formatted exactly like m.efi: coloured prefix, grey message. */
static void Log(LOG_LVL lvl, const char *fmt, ...)
{
    char     msg[512];
    unsigned ms, us;
    va_list  ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    Stamp(&ms, &us);
    printf("%s %04u " RAIL " %6u.%03u ms " RAIL " [%s] " RAIL " %s%s%s\n",
           kLvl[lvl].colour, ++g_seq, ms, us, kLvl[lvl].tag,
           C_MSG, msg, C_RESET);
}

/* A double-ruled banner box, matching the driver's Banner(). */
static void Banner(const char *title, const char *sub)
{
    const int inner = 58;
    int i;

    printf("%s" R_TL, C_FRAME);
    for (i = 0; i < inner; i++) fputs(R_H, stdout);
    printf(R_TR "\n");

    printf(R_V "  %-*s" R_V "\n", inner - 2, title);
    if (sub) printf(R_V "  %-*s" R_V "\n", inner - 2, sub);

    fputs(R_BL, stdout);
    for (i = 0; i < inner; i++) fputs(R_H, stdout);
    printf(R_BR "%s\n", C_RESET);
}

/* Turn on the privilege that gates GetFirmwareEnvironmentVariable/Set. */
static BOOL GrantFirmwarePrivilege(void)
{
    HANDLE            token;
    TOKEN_PRIVILEGES  tp;
    LUID              luid;
    BOOL              ok;

    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        return FALSE;
    }
    if (!LookupPrivilegeValueA(NULL, SE_SYSTEM_ENVIRONMENT_NAME, &luid)) {
        CloseHandle(token);
        return FALSE;
    }

    tp.PrivilegeCount           = 1;
    tp.Privileges[0].Luid       = luid;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;

    ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), NULL, NULL);
    if (ok && GetLastError() == ERROR_NOT_ALL_ASSIGNED) {
        ok = FALSE;                 /* privilege not held -- not elevated */
    }
    CloseHandle(token);
    return ok;
}

/* Read the current arm byte. Returns -1 if the variable does not exist. */
static int ReadArm(void)
{
    BYTE  value = 0;
    DWORD got   = GetFirmwareEnvironmentVariableExW(ARM_NAME, VENDOR_GUID,
                                                    &value, sizeof(value), NULL);
    if (got == 0) {
        return -1;                  /* absent (or unreadable) */
    }
    return value;
}

/* Write one arm byte. */
static BOOL WriteArm(BYTE value)
{
    return SetFirmwareEnvironmentVariableExW(ARM_NAME, VENDOR_GUID,
                                             &value, sizeof(value), EFI_ATTR);
}

static void PrintTranscript(void)
{
    static char buf[8192];
    DWORD got = GetFirmwareEnvironmentVariableExW(LOG_NAME, VENDOR_GUID,
                                                  buf, sizeof(buf) - 1, NULL);
    DWORD i;

    if (got == 0) {
        Log(LvWarn, "no transcript in NVRAM -- driver has not run yet");
        return;
    }
    buf[got] = '\0';

    Banner("last boot transcript  (from m.efi)", "verbatim, oldest line first");
    fputs(C_MSG, stdout);
    for (i = 0; i < got && buf[i]; i++) {
        if (buf[i] == '|') fputs(RAIL, stdout);
        else               putchar(buf[i]);
    }
    fputs(C_RESET, stdout);
    if (got > 0 && buf[got - 1] != '\n') putchar('\n');
}

static void Usage(void)
{
    Banner("mctl  --  pre-EOP ME disable switch", "companion to m.efi (UEFI driver)");
    Log(LvInfo, "usage: mctl <arm|disarm|status>");
    Log(LvInfo, "  arm     : m.efi disables the ME on the next boot");
    Log(LvInfo, "  disarm  : m.efi logs proof only, ME left running (default)");
    Log(LvInfo, "  status  : show the switch and the last boot transcript");
}

int __cdecl main(int argc, char **argv)
{
    int arm;

    ConsoleInit();

    if (argc != 2) {
        Usage();
        return 2;
    }

    if (!GrantFirmwarePrivilege()) {
        Log(LvFail, "could not obtain SeSystemEnvironmentPrivilege");
        Log(LvInfo, "run this from an elevated (Administrator) prompt");
        return 1;
    }

    if (_stricmp(argv[1], "status") == 0) {
        Banner("mctl status", "Ctl switch + m.efi transcript");
        arm = ReadArm();
        if (arm < 0) {
            Log(LvInfo, "Ctl = (unset)  -> DISARMED (default; ME left running)");
        } else if (arm == 1) {
            Log(LvGood, "Ctl = 1  -> ARMED (ME disable fires next boot)");
        } else {
            Log(LvInfo, "Ctl = %d  -> DISARMED (ME left running)", arm);
        }
        PrintTranscript();
        return 0;
    }

    if (_stricmp(argv[1], "arm") == 0) {
        arm = 1;
    } else if (_stricmp(argv[1], "disarm") == 0) {
        arm = 0;
    } else {
        Usage();
        return 2;
    }

    Log(LvTx, "writing Ctl = %d to NVRAM (%ls)", arm, ARM_NAME);
    if (!WriteArm((BYTE)arm)) {
        DWORD e = GetLastError();
        Log(LvFail, "SetFirmwareEnvironmentVariableEx failed (err %lu)%s", e,
            e == ERROR_INVALID_FUNCTION
              ? " -- not a UEFI boot? firmware variables unavailable" : "");
        return 1;
    }

    Log(LvGood, "Ctl = %d  -> %s", arm, arm ? "ARMED" : "DISARMED");
    Log(LvStep, "reboot to apply");
    return 0;
}
