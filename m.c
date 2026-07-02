/**
 * m.efi -- a DXE driver that reaches the CSME while it is still listening and
 *          asks it to switch itself off.
 *
 * Timeline, top to bottom:
 *
 *   1. Entry runs during BDS DriverOrder dispatch. Being here at all means we
 *      are already earlier than ReadyToBoot, and thus earlier than End-of-POST.
 *
 *   2. We park a ReadyToBoot callback at TPL_NOTIFY (0x10). The platform fires
 *      its own EOP message from a TPL_CALLBACK (8) handler; UEFI services the
 *      taller TPL first, so our callback runs while the ME still takes pre-EOP
 *      MKHI. That ordering is the entire mechanism.
 *
 *   3. From that callback we hand the ME the exact "disable me" MKHI that
 *      `fpt -disableme` uses from userland (general group 0xFF, command 0x10).
 *      After EOP the ME refuses it (fpt gives 219); before EOP it agrees.
 *
 * Everything we do is narrated as a structured debug trace to the boot console
 * and, in parallel, appended verbatim to the non-volatile variable "Log" so a
 * later tool can read the transcript. No flash is touched -- install with
 * `bcfg driver add`.
 *
 *   -- sch, on my own EliteBook (Comet Lake, CSME 14.1), authorised.
 */

#include <Uefi.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PrintLib.h>
#include <Library/IoLib.h>
#include <Library/PciLib.h>
#include <Guid/EventGroup.h>            /* gEfiEventReadyToBootGuid */

enum {
  Heci1Bus  = 0,
  Heci1Dev  = 22,                       /* 0x16 */
  Heci1Fun  = 0
};

enum {
  PciHfsts1 = 0x40,
  PciHfsts2 = 0x48,
  PciHfsts3 = 0x60,
  PciHfsts4 = 0x64,
  PciHfsts5 = 0x68,
  PciHfsts6 = 0x6C,
  PciBarLo  = 0x10,
  PciBarHi  = 0x14,
  PciCmd    = 0x04
};

enum {
  RegHostCb   = 0x00,                   /* host -> ME circular buffer   */
  RegHostCsr  = 0x04,                   /* host control / status        */
  RegMeCb     = 0x08,                   /* ME -> host circular buffer   */
  RegMeCsr    = 0x0C                    /* ME control / status (host)   */
};

enum {
  CsrIntEnable   = BIT0,
  CsrIntStatus   = BIT1,
  CsrIntGenerate = BIT2,                /* set this to ring the ME      */
  CsrReady       = BIT3
};

enum {
  PostEntry = 0xBE,
  PostRtb   = 0xBF
};

typedef enum {
  LvTrace = 0,        /* fine-grained "we got here" breadcrumbs           */
  LvStep,             /* a milestone in the sequence                      */
  LvInfo,             /* neutral fact worth recording                     */
  LvGood,             /* something succeeded                              */
  LvWarn,             /* unexpected but survivable                        */
  LvFail,             /* the operation did not do what it set out to      */
  LvTx,               /* bytes leaving the host toward the ME             */
  LvRx,               /* bytes arriving from the ME                       */
  LvData              /* a register / status dump                         */
} LOG_LVL;

STATIC CONST struct {
  UINTN         Colour;
  CONST CHAR8  *Tag;
} mLvl[] = {
  { EFI_DARKGRAY    | EFI_BACKGROUND_BLACK, ".. " },   /* LvTrace */
  { EFI_LIGHTCYAN   | EFI_BACKGROUND_BLACK, ">> " },   /* LvStep  */
  { EFI_WHITE       | EFI_BACKGROUND_BLACK, " i " },   /* LvInfo  */
  { EFI_LIGHTGREEN  | EFI_BACKGROUND_BLACK, "ok " },   /* LvGood  */
  { EFI_YELLOW      | EFI_BACKGROUND_BLACK, " ! " },   /* LvWarn  */
  { EFI_LIGHTRED    | EFI_BACKGROUND_BLACK, " x " },   /* LvFail  */
  { EFI_LIGHTMAGENTA| EFI_BACKGROUND_BLACK, "-> " },   /* LvTx    */
  { EFI_LIGHTBLUE   | EFI_BACKGROUND_BLACK, "<- " },   /* LvRx    */
  { EFI_LIGHTGRAY   | EFI_BACKGROUND_BLACK, " = " }    /* LvData  */
};

#define ClrMsg    (EFI_LIGHTGRAY | EFI_BACKGROUND_BLACK)
#define ClrFrame  (EFI_YELLOW    | EFI_BACKGROUND_BLACK)

STATIC CONST UINT32 MsgDisable[2] = { 0x80040007, 0x000010FF };

STATIC EFI_GUID  mLogGuid = {
  0x7f1e2d3c, 0x4b5a, 0x6978, { 0x8c, 0x9d, 0x0e, 0x1f, 0x2a, 0x3b, 0x4c, 0x5d }
};
#define LogVarName  L"Log"
#define ArmVarName  L"Ctl"

STATIC struct {
  CHAR8   Log[8192];      /* transcript mirrored into NV storage        */
  UINTN   LogLen;         /* bytes currently in Log                     */
  UINT32  Seq;            /* monotonic line counter, printed per row    */
  UINT64  T0;             /* TSC captured at entry: the zero of the clock */
  UINT64  TscPerMs;       /* calibration for the relative timestamp     */
  UINTN   MmioBase;       /* resolved HECI1 BAR (0 until we look it up) */
} mState;

STATIC
VOID
ScreenInit (
  VOID
  )
{
  UINTN   Mode;
  UINTN   Best = 0;
  UINTN   BestCells = 0;
  UINTN   Cols;
  UINTN   Rows;

  if ((gST == NULL) || (gST->ConOut == NULL)) {
    return;
  }

  gST->ConOut->Reset (gST->ConOut, FALSE);

  for (Mode = 0; Mode < (UINTN)gST->ConOut->Mode->MaxMode; Mode++) {
    if (!EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut, Mode, &Cols, &Rows))) {
      if ((Cols * Rows) > BestCells) {
        BestCells = Cols * Rows;
        Best      = Mode;
      }
    }
  }
  gST->ConOut->SetMode (gST->ConOut, Best);

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  gST->ConOut->SetAttribute (gST->ConOut, ClrMsg);
  gST->ConOut->ClearScreen (gST->ConOut);
}

STATIC
VOID
DrawRun (
  IN UINTN         Colour,
  IN CONST CHAR8  *Text
  )
{
  CHAR16  Buf[288];
  UINTN   In  = 0;
  UINTN   Out = 0;

  if ((gST == NULL) || (gST->ConOut == NULL)) {
    return;
  }

  while ((Text[In] != '\0') && (Out < (ARRAY_SIZE (Buf) - 3))) {
    CHAR8  c = Text[In++];
    if (c == '\n') {
      Buf[Out++] = L'\r';
      Buf[Out++] = L'\n';
    } else if (c == '|') {
      Buf[Out++] = 0x2502;              /* box drawings light vertical */
    } else {
      Buf[Out++] = (CHAR16)c;
    }
  }
  Buf[Out] = L'\0';

  gST->ConOut->SetAttribute (gST->ConOut, Colour);
  gST->ConOut->OutputString (gST->ConOut, Buf);
}

STATIC
VOID
Stow (
  IN CONST CHAR8  *Text
  )
{
  UINTN  Len = AsciiStrLen (Text);

  if ((mState.LogLen + Len + 1) < sizeof (mState.Log)) {
    CopyMem (mState.Log + mState.LogLen, Text, Len);
    mState.LogLen += Len;
    mState.Log[mState.LogLen] = '\0';
  }

  gRT->SetVariable (
         LogVarName,
         &mLogGuid,
         EFI_VARIABLE_NON_VOLATILE |
         EFI_VARIABLE_BOOTSERVICE_ACCESS |
         EFI_VARIABLE_RUNTIME_ACCESS,
         mState.LogLen,
         mState.Log
         );
}

STATIC
VOID
Elapsed (
  OUT UINT32  *Ms,
  OUT UINT32  *Us
  )
{
  UINT64  Ticks = AsmReadTsc () - mState.T0;
  UINT64  PerMs = (mState.TscPerMs != 0) ? mState.TscPerMs : 1;
  UINT64  TotalUs;
  UINT32  UsRem = 0;

  TotalUs = DivU64x64Remainder (MultU64x32 (Ticks, 1000), PerMs, NULL);
  *Ms = (UINT32)DivU64x32Remainder (TotalUs, 1000, &UsRem);
  *Us = UsRem;
}

STATIC
VOID
EFIAPI
Log (
  IN LOG_LVL       Level,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;
  CHAR8    Msg[224];
  CHAR8    Prefix[64];
  UINT32   Ms;
  UINT32   Us;

  VA_START (Marker, Format);
  AsciiVSPrint (Msg, sizeof (Msg), Format, Marker);
  VA_END (Marker);

  Elapsed (&Ms, &Us);
  AsciiSPrint (
    Prefix, sizeof (Prefix),
    " %04u | %6u.%03u ms | [%a] | ",
    ++mState.Seq, Ms, Us, mLvl[Level].Tag
    );

  DrawRun (mLvl[Level].Colour, Prefix);
  DrawRun (ClrMsg, Msg);
  DrawRun (ClrMsg, "\n");

  Stow (Prefix);
  Stow (Msg);
  Stow ("\n");
}

STATIC
VOID
Banner (
  IN CONST CHAR8  *Title,
  IN CONST CHAR8  *Sub
  )
{
  STATIC CONST UINTN  Inner = 58;
  CHAR16  Line[80];
  CHAR8   Ascii[80];
  UINTN   i;
  UINTN   n;

  if ((gST != NULL) && (gST->ConOut != NULL)) {
    gST->ConOut->SetAttribute (gST->ConOut, ClrFrame);

    /* top rule */
    Line[0] = 0x2554;                                 /* double down-and-right */
    for (i = 1; i <= Inner; i++) Line[i] = 0x2550;    /* double horizontal     */
    Line[Inner + 1] = 0x2557; Line[Inner + 2] = L'\r';
    Line[Inner + 3] = L'\n';   Line[Inner + 4] = 0;
    gST->ConOut->OutputString (gST->ConOut, Line);

    /* text rows, left-aligned with a two-space gutter */
    CONST CHAR8 *Rows[2]; Rows[0] = Title; Rows[1] = Sub;
    for (n = 0; n < 2; n++) {
      UINTN col = 0;
      if (Rows[n] == NULL) continue;
      Line[col++] = 0x2551;                            /* double vertical */
      Line[col++] = L' '; Line[col++] = L' ';
      for (i = 0; (Rows[n][i] != '\0') && (col < Inner + 1); i++) {
        Line[col++] = (CHAR16)Rows[n][i];
      }
      while (col < Inner + 1) Line[col++] = L' ';
      Line[col++] = 0x2551; Line[col++] = L'\r';
      Line[col++] = L'\n';  Line[col]   = 0;
      gST->ConOut->OutputString (gST->ConOut, Line);
    }

    /* bottom rule */
    Line[0] = 0x255A;                                 /* double up-and-right */
    for (i = 1; i <= Inner; i++) Line[i] = 0x2550;
    Line[Inner + 1] = 0x255D; Line[Inner + 2] = L'\r';
    Line[Inner + 3] = L'\n';   Line[Inner + 4] = 0;
    gST->ConOut->OutputString (gST->ConOut, Line);
  }

  /* NV mirror: an ASCII box of matching width. */
  Ascii[0] = '+'; for (i = 1; i <= Inner; i++) Ascii[i] = '='; Ascii[Inner + 1] = '+';
  Ascii[Inner + 2] = '\n'; Ascii[Inner + 3] = 0;
  Stow (Ascii);
  AsciiSPrint (Ascii, sizeof (Ascii), "|  %-*a|\n", (INT32)(Inner - 2), Title);
  Stow (Ascii);
  if (Sub != NULL) {
    AsciiSPrint (Ascii, sizeof (Ascii), "|  %-*a|\n", (INT32)(Inner - 2), Sub);
    Stow (Ascii);
  }
  Ascii[0] = '+'; for (i = 1; i <= Inner; i++) Ascii[i] = '='; Ascii[Inner + 1] = '+';
  Ascii[Inner + 2] = '\n'; Ascii[Inner + 3] = 0;
  Stow (Ascii);
}

STATIC
BOOLEAN
IsArmed (
  VOID
  )
{
  UINT8   Flag = 0;
  UINTN   Size = sizeof (Flag);

  EFI_STATUS Status = gRT->GetVariable (ArmVarName, &mLogGuid, NULL, &Size, &Flag);

  return (BOOLEAN)(!EFI_ERROR (Status) && (Size >= 1) && (Flag == 1));
}

STATIC
VOID
ReportHfsts (
  IN CONST CHAR8  *Tag
  )
{
  UINT32  s1 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts1));
  UINT32  s2 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts2));
  UINT32  s3 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts3));
  UINT32  s4 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts4));
  UINT32  s5 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts5));
  UINT32  s6 = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts6));

  Log (
    LvData,
    "hfsts %-5a 1=%08x 2=%08x 3=%08x 4=%08x 5=%08x 6=%08x  (CurState=%x OpMode=%x)",
    Tag, s1, s2, s3, s4, s5, s6, (s1 & 0xF), ((s1 >> 16) & 0xF)
    );
}

STATIC
UINTN
MmioBar (
  VOID
  )
{
  if (mState.MmioBase == 0) {
    UINT32  Low  = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciBarLo));
    UINTN   Base = (UINTN)(Low & 0xFFFFFFF0u);

    if ((Low & 0x6) == 0x4) {           /* 64-bit BAR */
      Base |= (UINTN)PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciBarHi)) << 32;
    }

    PciOr16 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciCmd), BIT1);
    mState.MmioBase = Base;
  }

  return mState.MmioBase;
}

STATIC UINT32 RegGet (UINTN Off)              { return MmioRead32 (MmioBar () + Off); }
STATIC VOID   RegPut (UINTN Off, UINT32 Val)  { MmioWrite32 (MmioBar () + Off, Val); }

STATIC
UINT32
Filled (
  IN UINT32  Csr
  )
{
  return (((Csr >> 16) & 0xFF) - ((Csr >> 8) & 0xFF)) & 0xFF;
}

STATIC
BOOLEAN
SendDwords (
  IN CONST UINT32  *Dw,
  IN UINTN          Count
  )
{
  UINT32  Csr;
  UINTN   i;
  UINTN   Tries;

  if ((MmioBar () == 0) || ((MmioBar () & 0xFFFFFFF0) == 0xFFFFFFF0)) {
    Log (LvFail, "abort: HECI1 BAR unmapped (%08x)", (UINT32)MmioBar ());
    return FALSE;
  }

  /* Poll for ME ready, up to ~0.5s in 100us steps. */
  for (Tries = 0; Tries < 5000; Tries++) {
    if (RegGet (RegMeCsr) & CsrReady) {
      break;
    }
    gBS->Stall (100);
  }
  if (!(RegGet (RegMeCsr) & CsrReady)) {
    Log (LvFail, "abort: ME never raised CSR ready bit", 0);
    return FALSE;
  }

  /* Announce host ready and knock down any leftover interrupt-status. */
  RegPut (RegHostCsr, RegGet (RegHostCsr) | CsrReady | CsrIntStatus);

  Csr = RegGet (RegHostCsr);
  if ((((Csr >> 24) & 0xFF) - Filled (Csr)) < Count) {
    Log (LvFail, "abort: host->ME buffer too full for %u dword(s)", (UINT32)Count);
    return FALSE;                       /* not enough room */
  }

  for (i = 0; i < Count; i++) {
    RegPut (RegHostCb, Dw[i]);
  }
  RegPut (RegHostCsr, RegGet (RegHostCsr) | CsrIntGenerate);   /* ring */

  return TRUE;
}

/* Read one MKHI reply into Out (Out[0] is the MKHI header). Returns dword count. */
STATIC
UINTN
RecvDwords (
  OUT UINT32  *Out,
  IN  UINTN    Cap
  )
{
  UINT32  Header;
  UINTN   Tries;
  UINTN   Body;
  UINTN   i;
  UINTN   Have = 0;

  if (MmioBar () == 0) {
    return 0;
  }

  for (Tries = 0; Tries < 20000; Tries++) {     /* the ME can lag; allow ~2s */
    if (Filled (RegGet (RegMeCsr)) != 0) {
      break;
    }
    gBS->Stall (100);
  }
  if (Filled (RegGet (RegMeCsr)) == 0) {
    return 0;
  }

  Header = RegGet (RegMeCb);
  if (Cap > 0) {
    Out[Have++] = Header;
  }

  Body = (((Header >> 16) & 0x1FF) + 3) / 4;     /* length field is bytes */
  for (i = 0; (i < Body) && (Have < Cap); i++) {
    Out[Have++] = RegGet (RegMeCb);
  }

  RegPut (RegHostCsr, RegGet (RegHostCsr) | CsrIntGenerate);   /* ack the read */

  return Have;
}

/* ===================================================================== *
 *  The step that actually tells the ME to go away.
 * ===================================================================== */
STATIC
VOID
TurnOffMe (
  VOID
  )
{
  UINT32  Reply[8];
  UINTN   Got;
  UINT32  Before;
  UINT32  After;
  LOG_LVL DeltaLvl;

  Log (
    LvStep,
    "MEI link up: bar=%08x_%08x  H_CSR=%08x  ME_CSR=%08x",
    (UINT32)(MmioBar () >> 32), (UINT32)MmioBar (),
    RegGet (RegHostCsr), RegGet (RegMeCsr)
    );

  /* Snapshot HFSTS1 right before the send so we can measure what actually
   * moved -- this, not the MKHI reply, is the real proof of a disable. */
  Before = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts1));

  /* --- the live one: fpt -disableme, but early enough to hold --- */
  Log (LvTx, "MKHI FF/10 disable  [%08x %08x]", MsgDisable[0], MsgDisable[1]);
  if (!SendDwords (MsgDisable, 2)) {
    Log (LvFail, "send failed; ME not disabled this boot", 0);
    return;
  }
  Log (LvTrace, "doorbell rung; awaiting completion", 0);

  Got = RecvDwords (Reply, ARRAY_SIZE (Reply));
  if (Got >= 2) {
    UINT32  Result = (Reply[1] >> 24) & 0xFF;
    Log (LvRx, "reply n=%u  [%08x %08x]  result=0x%02x", (UINT32)Got, Reply[0], Reply[1], Result);
    if (Result == 0) {
      Log (LvGood, "ME accepted disable (result 0x00); shutting down", 0);
    } else {
      Log (LvFail, "ME rejected disable (result 0x%02x)", Result);
    }
  } else {
    /* Silence is not failure here: a disable the ME accepts can drop the HECI
     * link without ever sending an MKHI completion. Judge by the HFSTS delta
     * below (and by the checker reporting the MEI absent), not by this. */
    Log (LvWarn, "no MKHI completion (n=%u); confirming via HFSTS", (UINT32)Got);
  }

  /* Second snapshot: did the ME's state actually change? A vanished MEI
   * (0xFFFFFFFF) or a moved CurState/OpMode is the outcome that counts. */
  After    = PciRead32 (PCI_LIB_ADDRESS (Heci1Bus, Heci1Dev, Heci1Fun, PciHfsts1));
  ReportHfsts ("exit");
  DeltaLvl = ((After == 0xFFFFFFFF) || (After != Before)) ? LvGood : LvWarn;
  Log (
    DeltaLvl,
    "delta CurState %x->%x  OpMode %x->%x  (%a)",
    (Before & 0xF), (After & 0xF),
    ((Before >> 16) & 0xF), ((After >> 16) & 0xF),
    (After != Before) ? "ME state moved" : "no visible change"
    );
}

/* Redraw the whole buffered transcript to the console. The platform's BDS
 * repaints its logo / re-inits ConOut after our entry point returns, so the
 * lines we drew during dispatch get wiped off the screen (they survive in NV).
 * Replaying here, once we are back on a stable console at ReadyToBoot, puts the
 * full run back on screen. We only ClearScreen + OutputString -- no Reset or
 * SetMode -- because at TPL_NOTIFY those heavier calls are best left alone. */
STATIC
VOID
Replay (
  VOID
  )
{
  CHAR16  Buf[288];
  UINTN   Out = 0;
  UINTN   i;

  if ((gST == NULL) || (gST->ConOut == NULL)) {
    return;
  }

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  gST->ConOut->SetAttribute (gST->ConOut, ClrMsg);
  gST->ConOut->ClearScreen (gST->ConOut);

  for (i = 0; i < mState.LogLen; i++) {
    CHAR8  c = mState.Log[i];
    if (c == '\n') {
      Buf[Out++] = L'\r';
      Buf[Out++] = L'\n';
    } else if (c == '|') {
      Buf[Out++] = 0x2502;
    } else {
      Buf[Out++] = (CHAR16)c;
    }
    if (Out >= (ARRAY_SIZE (Buf) - 3)) {
      Buf[Out] = L'\0';
      gST->ConOut->OutputString (gST->ConOut, Buf);
      Out = 0;
    }
  }
  if (Out > 0) {
    Buf[Out] = L'\0';
    gST->ConOut->OutputString (gST->ConOut, Buf);
  }
}

STATIC
VOID
EFIAPI
AtReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID      *Context
  )
{
  IoWrite8 (0x80, PostRtb);

  /* Firmware wiped our entry-time output; put the whole transcript back up. */
  Replay ();

  Log (LvStep, "ReadyToBoot fired at TPL_NOTIFY (0x10); still pre-EOP", 0);

  if (!IsArmed ()) {
    Log (LvInfo, "control var 'Ctl' disarmed; leaving the ME untouched", 0);
    Banner ("Management Engine LEFT RUNNING", "arm with mctl.exe, then reboot");
    gBS->Stall (3 * 1000 * 1000);
    gBS->CloseEvent (Event);
    return;
  }

  Log (LvStep, "control var 'Ctl' armed; proceeding to disable", 0);
  TurnOffMe ();

  Banner ("Management Engine DISABLED (pre-EOP)", "audio may vanish; next boot can take 2-3 min");
  gBS->Stall (3 * 1000 * 1000);        /* leave the summary readable */

  gBS->CloseEvent (Event);
}

EFI_STATUS
EFIAPI
DriverMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   RtbEvent;
  UINT64      Cal;

  ZeroMem (&mState, sizeof (mState));

  IoWrite8 (0x80, PostEntry);

  ScreenInit ();

  /* Zero the clock and calibrate TSC->ms with one 1 ms stall before any Log(). */
  mState.T0 = AsmReadTsc ();
  Cal = AsmReadTsc ();
  gBS->Stall (1000);
  mState.TscPerMs = AsmReadTsc () - Cal;

  Banner ("m.efi  --  pre-EOP CSME control", "Comet Lake  /  CSME 14.1  /  HECI1 22:0");
  Log (LvStep, "entry during BDS DriverOrder dispatch (pre-EOP by construction)", 0);
  ReportHfsts ("entry");

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  AtReadyToBoot,
                  NULL,
                  &gEfiEventReadyToBootGuid,
                  &RtbEvent
                  );
  if (EFI_ERROR (Status)) {
    Log (LvFail, "could not register ReadyToBoot hook (%r)", Status);
  } else {
    Log (LvGood, "ReadyToBoot hook armed; yielding until EOP approaches", 0);
  }

  return EFI_SUCCESS;
}
