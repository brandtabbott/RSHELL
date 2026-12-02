/*
   RSHELL - remote command shell for DOS over mTCP.

   Listens on a TCP port. Each line received from the client is run with
   COMMAND.COM. Console output (stdout and stderr) is captured live through
   INT 29h, shown in a full-screen pane on the DOS machine, and streamed to
   the client. While the command runs, the client's keystrokes are fed to it
   through the BIOS keyboard buffer, or as simulated keyboard interrupts if
   the program has its own keyboard handler.

   -file falls back to capturing stdout in a temp file (Phase A behaviour).

   Built on mTCP by Michael B. Brutman (GPLv3).
*/

#include <conio.h>
#include <dos.h>
#include <direct.h>
#include <io.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "types.h"
#include "trace.h"
#include "utils.h"
#include "packet.h"
#include "arp.h"
#include "ip.h"
#include "tcp.h"
#include "tcpsockm.h"
#include "timer.h"


#define RSHELL_VERSION   "1.0.0"
#define RCV_BUF_SIZE     (1024)
#define CMD_MAX          (100)     // COMMAND /C limit is 127 incl. "/C" and -file redirect
#define SEND_STALL_MS    (30000ul) // Give up if the client stops reading
#define XMIT_BUFS        (8)       // TCP send buffers (segments in flight)
#define SMALL_MTU        (576)     // Keeps each send buffer ~600 bytes


// ---------------------------------------------------------------------------
// DOS-free time(). mTCP's ARP code stamps cache entries with time(NULL), and
// ARP packets can be processed inside our INT 28h/29h hooks while DOS is
// busy. The C library's time() calls INT 21h, and re-entering DOS there
// overwrote DOS's own stack frame, so the machine crashed when the command
// finished (CPU ended up at 0000:00xx). ARP only compares these stamps, so
// seconds since midnight from the BIOS tick counter is plenty.

// (Not including <time.h>: its C++ using-declaration conflicts with this.
// Watcom's time_t is unsigned long.)
extern "C" unsigned long time( unsigned long *tloc ) {
  uint32_t ticks = *(volatile uint32_t far *)MK_FP( 0x40, 0x6C );
  unsigned long t = ticks / 18;
  if ( tloc ) *tloc = t;
  return t;
}


// ---------------------------------------------------------------------------
// Options and state

static uint16_t ListenPort = 2000;
static char     TmpFile[80];
static uint8_t  FileMode = 0;      // -file: Phase A capture via temp file
static uint8_t  InHook = 0;        // a child is running with our hooks active
static uint8_t  Hook28 = 1;        // -no28 disables the INT 28h (input) hook
static uint8_t  Hook29 = 1;        // -no29 disables the INT 29h (output) hook
static uint8_t  HookTick = 1;      // -notick disables the INT 08h (timer) service
// Variables the INT 29h fast path in HOOKS.ASM works on directly.
extern "C" {
  uint8_t  DebugMarks = 0;         // -debug shows hook progress markers
  uint8_t  PaneW;                  // pane: inner width
  uint8_t  CurCol = 0;             //       cursor column (in the last row)
  uint8_t  PaneDirty = 0;          //       shadow scrolled but screen not redrawn yet
  uint8_t  CurAttr;                //       attribute for new text
  uint16_t far *ShLast;            //       shadow copy: start of the last row
  uint16_t far *VidLast;           //       screen: same row, inside the border
  char     OutBuf[512];            // output batch for the client
  uint16_t OutLen;
}
#pragma aux DebugMarks "*"
#pragma aux PaneW "*"
#pragma aux CurCol "*"
#pragma aux PaneDirty "*"
#pragma aux CurAttr "*"
#pragma aux ShLast "*"
#pragma aux VidLast "*"
#pragma aux OutBuf "*"
#pragma aux OutLen "*"
static uint8_t  ScanMode = 1;      // keys as scancodes: 0 never (-noscan), 1 if INT 9 is hooked, 2 always (-scan)
static uint8_t  AutoScreen = 1;    // -noauto: never switch to screen mode by itself

static TcpSocket *Client = NULL;
static char       ClientDesc[40];

static char     CmdLine[CMD_MAX + 1];
static uint16_t CmdLen = 0;        // 16-bit: Watcom 1.9 indexed with a stale BH when this was uint8_t
static uint8_t  CmdOverflow = 0;

static uint8_t  StartDrive;        // 1 = A:
static char     StartDir[80];
static char     ProgPath[80];      // our own EXE, without the extension
static char     RestartCmd[16];    // what to type at the prompt to run us again
static char     RestartName[80];   //  the program part of it

volatile uint8_t CtrlBreakDetected = 0;
static uint8_t   QuitRequested = 0;
static uint8_t   RestartRequested = 0;   // *restart: quit, then run ourselves again

void __interrupt __far ctrlBreakHandler( ) { CtrlBreakDetected = 1; }
void __interrupt __far ctrlCHandler( ) { }


// ---------------------------------------------------------------------------
// Screen: a single bordered pane with a title, a status on the bottom
// border, and a key bar on the last row. A shadow copy of the pane contents
// lets us repaint after a child program scribbles on the screen.

#define MAX_ROWS (50)
#define MAX_COLS (80)

static uint16_t far *Video;
static uint8_t  ScrRows, ScrCols;
static uint8_t  OrigMode;
static uint16_t OrigCursor;
static uint8_t  IsMono;

static uint8_t  PaneH;                  // inner height (width: PaneW)
// Shadow copy of the pane, PaneH rows of PaneW cells, allocated to fit.
static uint16_t far *Shadow;
#define SH(r, c)  Shadow[ (uint16_t)(r) * PaneW + (c) ]
static uint8_t  PaneScrolled = 0;       // set whenever the shadow scrolls

static uint8_t ATTR_TEXT   = 0x07;
static uint8_t ATTR_BORDER = 0x07;
static uint8_t ATTR_TITLE  = 0x70;
static uint8_t ATTR_CMD    = 0x0E;
static uint8_t ATTR_INFO   = 0x03;
static uint8_t ATTR_ERR    = 0x0C;
static uint8_t ATTR_BAR    = 0x70;
static uint8_t ATTR_BARKEY = 0x70;


static char Title[80];
static char Status[60];


static void shutdown( int rc );

static uint8_t biosGetMode( uint8_t *cols ) {
  union REGS r;
  r.h.ah = 0x0F;
  int86( 0x10, &r, &r );
  *cols = r.h.ah;
  return r.h.al;
}

static void biosSetMode( uint8_t mode ) {
  union REGS r;
  r.h.ah = 0x00; r.h.al = mode;
  int86( 0x10, &r, &r );
}

static void biosSetCursorShape( uint16_t shape ) {
  union REGS r;
  r.h.ah = 0x01; r.x.cx = shape;
  int86( 0x10, &r, &r );
}

static void biosSetCursorPos( uint8_t row, uint8_t col ) {
  union REGS r;
  r.h.ah = 0x02; r.h.bh = 0; r.h.dh = row; r.h.dl = col;
  int86( 0x10, &r, &r );
}


static void screenDetect( void ) {
  uint8_t cols;
  uint8_t mode = biosGetMode( &cols );
  IsMono = ( mode == 7 );
  Video = (uint16_t far *)MK_FP( IsMono ? 0xB000 : 0xB800, 0 );

  uint8_t rowsM1 = *(uint8_t far *)MK_FP( 0x40, 0x84 );   // EGA/VGA only
  ScrRows = ( rowsM1 >= 24 && rowsM1 < MAX_ROWS ) ? rowsM1 + 1 : 25;
  ScrCols = ( cols > MAX_COLS ) ? MAX_COLS : cols;
  if ( ScrCols < 40 ) ScrCols = 40;

  PaneW = ScrCols - 2;
  PaneH = ScrRows - 3;     // top border, bottom border, key bar

  if ( IsMono || mode == 2 || mode == 0 ) {
    ATTR_CMD = 0x0F; ATTR_INFO = 0x07; ATTR_ERR = 0x0F;
  }
  else {
    ATTR_BARKEY = 0x74;
  }
}


static void screenInit( void ) {
  uint8_t cols;
  OrigMode = biosGetMode( &cols );
  OrigCursor = *(uint16_t far *)MK_FP( 0x40, 0x60 );
  screenDetect( );
  uint16_t cells = (uint16_t)PaneH * PaneW;
  Shadow = (uint16_t far *)_fmalloc( cells * 2 );
  if ( Shadow == NULL ) {
    fprintf( stderr, "Not enough memory for the screen buffer\n" );
    shutdown( 1 );
  }
  for ( uint16_t i = 0; i < cells; i++ ) Shadow[i] = (ATTR_TEXT << 8) | ' ';
  ShLast  = &SH( PaneH - 1, 0 );
  VidLast = Video + PaneH * ScrCols + 1;
  CurCol = 0;
  CurAttr = ATTR_TEXT;
}


static void putCell( uint8_t row, uint8_t col, char ch, uint8_t attr ) {
  Video[ row * ScrCols + col ] = (attr << 8) | (uint8_t)ch;
}

static void putStr( uint8_t row, uint8_t col, const char *s, uint8_t attr, uint8_t maxLen ) {
  while ( *s && maxLen && col < ScrCols ) {
    putCell( row, col++, *s++, attr );
    maxLen--;
  }
}


static void drawFrame( void ) {
  uint8_t last = ScrRows - 2;

  // Corners and borders (single line box)
  putCell( 0, 0, (char)0xDA, ATTR_BORDER );
  putCell( 0, ScrCols - 1, (char)0xBF, ATTR_BORDER );
  putCell( last, 0, (char)0xC0, ATTR_BORDER );
  putCell( last, ScrCols - 1, (char)0xD9, ATTR_BORDER );
  for ( uint8_t c = 1; c < ScrCols - 1; c++ ) {
    putCell( 0, c, (char)0xC4, ATTR_BORDER );
    putCell( last, c, (char)0xC4, ATTR_BORDER );
  }
  for ( uint8_t r = 1; r < last; r++ ) {
    putCell( r, 0, (char)0xB3, ATTR_BORDER );
    putCell( r, ScrCols - 1, (char)0xB3, ATTR_BORDER );
  }

  // Title tab, top-left like a file manager panel
  char buf[82];
  sprintf( buf, " %s ", Title );
  putStr( 0, 2, buf, ATTR_TITLE, ScrCols - 4 );

  // Status, right-aligned on the bottom border
  sprintf( buf, " %s ", Status );
  uint8_t len = strlen( buf );
  if ( len > ScrCols - 4 ) len = ScrCols - 4;
  putStr( last, ScrCols - 2 - len, buf, ATTR_BORDER, len );

  // Key bar
  uint8_t kb = ScrRows - 1;
  for ( uint8_t c2 = 0; c2 < ScrCols; c2++ ) putCell( kb, c2, ' ', ATTR_BAR );
  uint8_t col = 1;
  putStr( kb, col, "F2", ATTR_BARKEY, 2 );   col += 3;
  putStr( kb, col, "Drop client", ATTR_BAR, 11 ); col += 14;
  putStr( kb, col, "F10", ATTR_BARKEY, 3 );  col += 4;
  putStr( kb, col, "Quit", ATTR_BAR, 4 );
  sprintf( buf, "RSHELL %s ", RSHELL_VERSION );
  putStr( kb, ScrCols - strlen( buf ), buf, ATTR_BAR, 20 );
}


static void drawPane( void ) {
  for ( uint8_t r = 0; r < PaneH; r++ )
    _fmemcpy( Video + (r + 1) * ScrCols + 1, &SH( r, 0 ), PaneW * 2 );
  PaneDirty = 0;
}


static void repaint( void ) {
  drawFrame( );
  drawPane( );
}


static void setTitle( void ) {
  if ( getcwd( Title, sizeof( Title ) ) == NULL ) strcpy( Title, "?" );
}

static void setStatus( const char *s ) {
  strncpy( Status, s, sizeof( Status ) - 1 );
  Status[ sizeof( Status ) - 1 ] = 0;
}


static void paneScroll( void ) {
  _fmemmove( &SH( 0, 0 ), &SH( 1, 0 ), (uint16_t)PaneW * 2 * (PaneH - 1) );
  uint16_t far *p = ShLast;
  for ( uint8_t c = PaneW; c; c-- ) *p++ = (ATTR_TEXT << 8) | ' ';
  CurCol = 0;
  PaneScrolled = 1;
}


// Called for every character of output, so printable characters take a
// short path with no multiplies.
static void panePutc( char ch ) {
  if ( (uint8_t)ch >= 0x20 ) {
    if ( CurCol >= PaneW ) paneScroll( );
    ShLast[CurCol++] = (CurAttr << 8) | (uint8_t)ch;
    return;
  }
  switch ( ch ) {
    case '\r': CurCol = 0; return;
    case '\n': paneScroll( ); return;
    case '\b': if ( CurCol ) CurCol--; return;
    case '\t': {
      uint8_t next = (CurCol + 8) & ~7;
      while ( CurCol < next ) {
        if ( CurCol >= PaneW ) { paneScroll( ); break; }
        ShLast[CurCol++] = (CurAttr << 8) | ' ';
      }
      return;
    }
    case 0x07: case 0x1A: return;    // bell, EOF marker
  }
  if ( CurCol >= PaneW ) paneScroll( );
  ShLast[CurCol++] = (CurAttr << 8) | (uint8_t)ch;
}


static void panePuts( const char *s, uint8_t attr ) {
  uint8_t old = CurAttr;
  CurAttr = attr;
  while ( *s ) panePutc( *s++ );
  CurAttr = old;
}


// Write a message line to the pane, starting on a fresh line.
static void paneMsg( uint8_t attr, const char *fmt, ... ) {
  char buf[160];
  va_list ap;
  va_start( ap, fmt );
  vsprintf( buf, fmt, ap );
  va_end( ap );
  if ( CurCol ) panePutc( '\n' );
  panePuts( buf, attr );
  panePutc( '\n' );
  drawPane( );
}


static void screenRestore( void ) {
  uint8_t cols;
  if ( biosGetMode( &cols ) != OrigMode ) biosSetMode( OrigMode );
  for ( uint8_t r = 0; r < ScrRows; r++ )
    for ( uint8_t c = 0; c < ScrCols; c++ ) putCell( r, c, ' ', 0x07 );
  biosSetCursorPos( 0, 0 );
  biosSetCursorShape( OrigCursor );
}


// ---------------------------------------------------------------------------
// Networking helpers

static void shutdown( int rc ) {
  Utils::endStack( );
  exit( rc );
}


static uint8_t checkKeys( void ) {
  if ( CtrlBreakDetected ) { QuitRequested = 1; return 1; }
  if ( !biosIsKeyReady( ) ) return 0;
  uint16_t key = biosKeyRead( );
  uint8_t ch = key & 0xFF, scan = key >> 8;
  if ( ch == 0 && scan == 0x44 ) { QuitRequested = 1; return 1; }   // F10
  if ( ch == 0 && scan == 0x3C ) return 2;                            // F2
  return 0;
}


// mTCP's retransmit timeout is SRTT + 4 * deviation. SRTT starts at its 10 s
// maximum, and RTT samples taken while a child runs silently (ACKs sit
// unprocessed) inflate the uncapped deviation, so one lost segment could
// stall the session for ~30 s on a ~20 ms LAN. Whenever nothing is awaiting
// an ACK, pull both back to LAN-sized values (timeout <= ~1.5 s). mTCP's own
// backoff while a retransmit is in progress is left alone.
#define RTT_MAX_SRTT  (9)    // ticks, ~0.5 s
#define RTT_MAX_DEV   (4)    // ticks

static void tameRtt( void ) {
  if ( Client == NULL || Tcp::Pending_Sent != 0 ) return;
  if ( Client->SRTT > RTT_MAX_SRTT ) Client->SRTT = RTT_MAX_SRTT;
  if ( Client->RTT_deviation > RTT_MAX_DEV ) Client->RTT_deviation = RTT_MAX_DEV;
}


// Send everything or fail. Returns 0 on success, -1 if the client is gone.
static int8_t sendAll( const char *buf, uint16_t len ) {
  if ( Client == NULL ) return -1;
  tameRtt( );
  clockTicks_t lastProgress = TIMER_GET_CURRENT( );
  while ( len ) {
    int16_t n = Client->send( (uint8_t *)buf, len );
    if ( n < 0 ) return -1;
    if ( n > 0 ) {
      buf += n; len -= n;
      lastProgress = TIMER_GET_CURRENT( );
    }
    Utils::processPackets( );
    if ( len ) {
      if ( Client->isRemoteClosed( ) || Client->isClosed( ) ) return -1;
      if ( Timer_diff( lastProgress, TIMER_GET_CURRENT( ) ) > TIMER_MS_TO_TICKS( SEND_STALL_MS ) ) return -1;
      // Inside a hook the keyboard belongs to the child program.
      if ( !InHook && checkKeys( ) ) return -1;
    }
  }
  return 0;
}

static int8_t sendStr( const char *s ) { return sendAll( s, strlen( s ) ); }


// Like DOS: a blank line separates each command's output from the next prompt.
static void sendPrompt( uint8_t first ) {
  char buf[90];
  setTitle( );
  sprintf( buf, "%s>", Title );
  if ( !first ) {
    sendStr( "\r\n" );
    if ( CurCol ) panePutc( '\n' );
    panePutc( '\n' );
  }
  sendStr( buf );
  if ( CurCol ) panePutc( '\n' );
  panePuts( buf, ATTR_CMD );
  drawFrame( );
  drawPane( );
}


// ---------------------------------------------------------------------------
// Running commands

static uint8_t hasRedirect( const char *s ) {
  return strchr( s, '>' ) != NULL;
}


// ---------------------------------------------------------------------------
// Live capture (default): INT 29h sees every character DOS writes to the
// console, stdout and stderr alike. INT 28h runs while DOS waits for
// keyboard input, so we can service the network and feed the client's
// keystrokes to the child through the BIOS keyboard buffer.

extern "C" {
  void __far Int29Tramp( void );
  void __far Int28Tramp( void );
  extern void (__interrupt __far * __far Old28)( );
  void hookOut( unsigned ch );
  void hookIdle( void );
  void __far Int16Tramp( void );
  extern void (__interrupt __far * __far Old16)( );
  void hookKbd( void );
  void __far Int08Tramp( void );
  extern void (__interrupt __far * __far OldTick)( );
  void hookTick( void );
  uint16_t ScrFirstDiff( uint16_t far *a, uint16_t far *b, uint16_t n );
  uint16_t ScrLastDiff( uint16_t far *a, uint16_t far *b, uint16_t n );
}
#pragma aux Int16Tramp "*"
#pragma aux Old16 "*"
#pragma aux hookKbd "*"
#pragma aux Int08Tramp "*"
#pragma aux OldTick "*"
#pragma aux hookTick "*"
#pragma aux ScrFirstDiff "*" parm [dx ax] [cx bx] [si] value [ax] modify [si]
#pragma aux ScrLastDiff "*" parm [dx ax] [cx bx] [si] value [ax] modify [si]
#pragma aux Int29Tramp "*"
#pragma aux Int28Tramp "*"
#pragma aux Old28 "*"
#pragma aux hookOut "*" parm [ax]
#pragma aux hookIdle "*"

extern "C" {
  extern void (__interrupt __far * __far Old29)( );
  extern uint8_t __far Pass29;
}
#pragma aux Old29 "*"
#pragma aux Pass29 "*"

// Debug-only INT 08h watcher (HOOKS.ASM): shows the interrupted CS:IP.
extern "C" {
  void __far Int08Watch( void );
  extern void (__interrupt __far * __far Old08)( );
  extern uint16_t __far WatchVideoSeg;
  extern uint16_t __far WatchOffset;
}
#pragma aux Int08Watch "*"
#pragma aux Old08 "*"
#pragma aux WatchVideoSeg "*"
#pragma aux WatchOffset "*"

static uint8_t WatchInstalled = 0;

static void watchInstall( void ) {
  WatchVideoSeg = FP_SEG( Video );
  WatchOffset = ( ScrCols - 17 ) * 2;
  _disable( );
  Old08 = _dos_getvect( 0x08 );
  _dos_setvect( 0x08, (void (__interrupt __far *)())Int08Watch );
  _enable( );
  WatchInstalled = 1;
}

static void watchRemove( void ) {
  if ( !WatchInstalled ) return;
  _disable( );
  _dos_setvect( 0x08, Old08 );
  _enable( );
  WatchInstalled = 0;
}

// Debug markers: a few cells at the top-right of the screen that show how
// far each hook got. If the machine hangs, they say where.
//   [0] I = hooks installed, R = the command returned
//   [1] counts INT 29h entries      [2] INT 29h stage
//   [3] counts INT 28h entries      [4] INT 28h stage
static void dbgMark( uint8_t pos, char ch ) {
  Video[ ScrCols - 7 + pos ] = 0x4F00 | (uint8_t)ch;
}
static void dbgCountMark( uint8_t pos ) {
  uint16_t far *cell = &Video[ ScrCols - 7 + pos ];
  uint8_t ch = (uint8_t)*cell;
  ch = ( ch < '0' || ch >= 'z' ) ? '0' : ch + 1;
  *cell = 0x4F00 | ch;
}
// Checked at the call site: these sit on the per-character path.
#define dbg( pos, ch )   if ( DebugMarks ) dbgMark( pos, ch ); else
#define dbgCount( pos )  if ( DebugMarks ) dbgCountMark( pos ); else
static clockTicks_t LastDraw;

static clockTicks_t LastFlush;     // when the last batch went out
static clockTicks_t BatchStart;    // when the pending batch began
static uint8_t      ClientDead;


// Send the pending batch. A scrolled pane is redrawn at most every other
// tick while output streams (force: always, e.g. when DOS goes idle).
static void flushOut( uint8_t force ) {
  if ( OutLen && !ClientDead ) {
    if ( sendAll( OutBuf, OutLen ) ) ClientDead = 1;
  }
  OutLen = 0;
  LastFlush = TIMER_GET_CURRENT( );
  if ( PaneDirty && ( force || Timer_diff( LastDraw, LastFlush ) >= 2 ) ) {
    drawPane( );
    LastDraw = LastFlush;
  }
}


static uint8_t ScreenMode;              // *screen is running (see below)


// ---------------------------------------------------------------------------
// Keys for the running program.
//
// The quick way in is the BIOS keyboard buffer, which is all a program
// that asks DOS or the BIOS for keys ever sees. A program with its own
// INT 9 handler (EDIT, QBasic, most full-screen programs) watches the
// keyboard itself: it reads each scancode from the keyboard port and
// follows presses and releases. EDIT opened a menu for a buffered Alt+F and
// then ignored everything, still waiting for an Alt release it had never
// been shown. Such a program gets every key as the keyboard would send it:
// modifiers down, key down, key up, modifiers up, each one a simulated
// keyboard interrupt (KbdSim in HOOKS.ASM), so its handler, any TSRs and the
// BIOS all see the same thing.

extern "C" {
  void KbdSim( unsigned scancode );
  extern uint16_t __far SimSteps;
}
#pragma aux KbdSim "*" parm [ax] modify [ax]
#pragma aux SimSteps "*"

// 8259 in-service register: non-zero inside a hardware interrupt handler.
extern uint8_t picInService( void );
#pragma aux picInService = \
  "mov al, 0Bh"  "out 20h, al"  "in al, 20h"  "mov ah, al" \
  "mov al, 0Ah"  "out 20h, al"  "mov al, ah" \
  value [al] modify [ax];

#define MOD_SHIFT   (1)       // same bits as an xterm modifier parameter, less one
#define MOD_ALT     (2)
#define MOD_CTRL    (4)

#define SCAN_WAIT   (0x00)    // queue marker: let the program take the key first
#define SCAN_KEY    (0xFF)    // queue marker: the next two bytes go into the buffer as they are
#define SCANQ_SIZE  (64)      // must divide 256
#define SCANQ_KEY   (16)      // most queue entries one key can need, with room to spare
#define KBD_ROOM    (13)      // BIOS buffer (15 keys): stop adding at this many

#define BDA_SHIFT   (*(volatile uint8_t far *)MK_FP( 0x40, 0x17 ))
#define BDA_KBHEAD  (*(volatile uint16_t far *)MK_FP( 0x40, 0x1A ))
#define BDA_KBTAIL  (*(volatile uint16_t far *)MK_FP( 0x40, 0x1C ))

static void far    *Int9AtStart;        // INT 9 vector when the command started
static uint8_t      ScanQ[SCANQ_SIZE];
static uint8_t      ScanHead, ScanTail; // free-running; index with & (SCANQ_SIZE - 1)
static uint8_t      ScanE0;             // the last scancode sent was the E0 prefix
static uint8_t      ScanUsed;           // this command was sent scancodes
static uint8_t      ScanWaiting;
static clockTicks_t ScanWaitStart;
static uint8_t      KeysSent;           // scans to run early after a key (see scanScreen)
static uint16_t     DiagSims, DiagSimSteps;


// Where the BIOS keyboard buffer is. Old XT BIOSes do not say.
static void kbdBufRange( uint16_t *start, uint16_t *end ) {
  *start = *(uint16_t far *)MK_FP( 0x40, 0x80 );
  *end   = *(uint16_t far *)MK_FP( 0x40, 0x82 );
  if ( *start == 0 || *end <= *start ) { *start = 0x1E; *end = 0x3E; }
}

// Keys waiting in the BIOS buffer.
static uint8_t kbdBufUsed( void ) {
  uint16_t start, end;
  kbdBufRange( &start, &end );
  int16_t n = BDA_KBTAIL - BDA_KBHEAD;
  if ( n < 0 ) n += end - start;
  return (uint8_t)( n >> 1 );
}

// Push a key into the BIOS keyboard buffer. Returns 0 if it is full.
static uint8_t bufferKey( uint16_t key ) {
  uint16_t start, end;
  kbdBufRange( &start, &end );

  _disable( );
  uint16_t t = BDA_KBTAIL;
  uint16_t next = t + 2;
  if ( next >= end ) next = start;
  if ( next == BDA_KBHEAD ) { _enable( ); return 0; }
  *(uint16_t far *)MK_FP( 0x40, t ) = key;
  BDA_KBTAIL = next;
  _enable( );
  return 1;
}


static uint8_t scanActive( void ) {
  if ( ScanHead != ScanTail ) return 1;         // keep what is queued in order
  if ( ScanMode != 1 ) return ScanMode;
  return *(void far * far *)MK_FP( 0, 0x09 * 4 ) != Int9AtStart;
}

static uint8_t scanFree( void ) { return SCANQ_SIZE - (uint8_t)( ScanTail - ScanHead ); }

static void scanPut( uint8_t b ) { ScanQ[ScanTail++ & ( SCANQ_SIZE - 1 )] = b; }

// Queue one key press. The modifiers stay down until the program has had
// its chance to take the key: some programs look at the shift state when
// they process the key, not when it arrives.
static void scanPress( uint8_t sc, uint8_t mods ) {
  // Cursor keys: with an enhanced-keyboard BIOS, send the grey keys (E0
  // prefix), which mean the same whatever NumLock says. An old BIOS only
  // knows the number pad, where Alt would start a character code.
  uint8_t ext = 0;
  if ( sc >= 0x47 && sc <= 0x53 ) {
    if ( *(uint8_t far *)MK_FP( 0x40, 0x96 ) & 0x10 ) ext = 1; else mods &= ~MOD_ALT;
  }
  if ( mods & MOD_CTRL )  scanPut( 0x1D );
  if ( mods & MOD_ALT )   scanPut( 0x38 );
  if ( mods & MOD_SHIFT ) scanPut( 0x36 );   // right Shift: TSR hotkeys tend to want the left one
  if ( ext ) scanPut( 0xE0 );
  scanPut( sc );
  if ( mods ) scanPut( SCAN_WAIT );
  if ( ext ) scanPut( 0xE0 );
  scanPut( sc | 0x80 );
  if ( mods & MOD_SHIFT ) scanPut( 0xB6 );
  if ( mods & MOD_ALT )   scanPut( 0xB8 );
  if ( mods & MOD_CTRL )  scanPut( 0x9D );
}

// Send queued scancodes, a few per call: each one runs the whole INT 9
// chain single-stepped, which takes a 4.77 MHz machine tens of milliseconds.
static void scanDeliver( void ) {
  if ( ScanHead == ScanTail ) return;
  _disable( );
  uint8_t busy = picInService( );
  _enable( );
  if ( busy ) return;                   // we are inside somebody's interrupt handler

  clockTicks_t now = TIMER_GET_CURRENT( );
  uint8_t sent = 0;
  while ( ScanHead != ScanTail && sent < 4 ) {
    uint8_t sc = ScanQ[ScanHead & ( SCANQ_SIZE - 1 )];
    uint8_t used = kbdBufUsed( );

    if ( sc == SCAN_WAIT ) {
      if ( used ) {
        if ( !ScanWaiting ) { ScanWaiting = 1; ScanWaitStart = now; return; }
        if ( Timer_diff( ScanWaitStart, now ) < 2 ) return;
      }
      ScanWaiting = 0;
      ScanHead++;
      continue;
    }

    if ( sc == SCAN_KEY || sc < 0x80 ) {
      // This may add a key. A program that never empties the BIOS buffer
      // (it reads the port only) would stop us here for good, so after a
      // second the buffer is emptied for it.
      if ( used >= KBD_ROOM ) {
        if ( !ScanWaiting ) { ScanWaiting = 1; ScanWaitStart = now; return; }
        if ( Timer_diff( ScanWaitStart, now ) < 18 ) return;
        BDA_KBHEAD = BDA_KBTAIL;
      }
      ScanWaiting = 0;
    }

    if ( sc == SCAN_KEY ) {
      bufferKey( ScanQ[( ScanHead + 1 ) & ( SCANQ_SIZE - 1 )] |
                 ( (uint16_t)ScanQ[( ScanHead + 2 ) & ( SCANQ_SIZE - 1 )] << 8 ) );
      ScanHead += 3;
      continue;
    }

    // Number pad cursor keys (old BIOS; never after E0) are digits while
    // NumLock is on, so it is off for the length of the key. Shift is left
    // alone: with Shift the BIOS says "digit" too, but a program with its
    // own handler goes by the scancode and the Shift state (EDIT selects
    // text), as it does for the real 83-key keyboard.
    uint8_t numLock = 0;
    if ( sc >= 0x47 && sc <= 0x53 && !ScanE0 ) {
      numLock = BDA_SHIFT & 0x20;
      BDA_SHIFT &= ~0x20;
    }
    ScanE0 = ( sc == 0xE0 );
    KbdSim( sc );
    BDA_SHIFT |= numLock;
    DiagSims++;
    DiagSimSteps = SimSteps;
    ScanHead++;
    sent++;
  }
}


// BIOS keys carry a scan code in the high byte. Some programs look at it,
// so give every key its US-layout scan code.
static const uint8_t LetterScan[26] = {
  0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
  0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C };

// Scan codes for ' ' (0x20) through '@' (0x40), and '[' .. '`', '{' .. '~'.
static const uint8_t PunctScan[33] = {
  0x39, 0x02, 0x28, 0x04, 0x05, 0x06, 0x08, 0x28, 0x0A, 0x0B, 0x09, 0x0D, 0x33,
  0x0C, 0x34, 0x35, 0x0B, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
  0x27, 0x27, 0x33, 0x0D, 0x34, 0x35, 0x03 };
static const uint8_t PunctScan2[6] = { 0x1A, 0x2B, 0x1B, 0x07, 0x0C, 0x29 };  // [ \ ] ^ _ `
static const uint8_t PunctScan3[4] = { 0x1A, 0x2B, 0x1B, 0x29 };              // { | } ~

static uint16_t asciiToKey( uint8_t ch ) {
  switch ( ch ) {
    case '\r': return 0x1C0D;
    case 0x08: return 0x0E08;
    case 0x1B: return 0x011B;
    case '\t': return 0x0F09;
  }
  static const uint8_t ctlScan[4] = { 0x2B, 0x1B, 0x07, 0x0C };  // Ctrl+\ ] 6 -
  uint8_t scan = 0;
  if ( ch == 0 ) return 0x0300;                                   // Ctrl+2 (NUL)
  if ( ch >= 1 && ch <= 26 ) scan = LetterScan[ch - 1];          // Ctrl+letter
  else if ( ch >= 0x1C && ch <= 0x1F ) scan = ctlScan[ch - 0x1C];
  else if ( ch >= 0x20 && ch <= 0x40 ) scan = PunctScan[ch - 0x20];
  else if ( ch >= 'A' && ch <= 'Z' ) scan = LetterScan[ch - 'A'];
  else if ( ch >= 'a' && ch <= 'z' ) scan = LetterScan[ch - 'a'];
  else if ( ch >= '[' && ch <= '`' ) scan = PunctScan2[ch - '['];
  else if ( ch >= '{' && ch <= '~' ) scan = PunctScan3[ch - '{'];
  return ( (uint16_t)scan << 8 ) | ch;
}


// Which key makes this BIOS key, and with which modifiers held? Returns the
// scancode, or 0 if no key does (characters above 127, for one).
static uint8_t keyToScan( uint16_t key, uint8_t *mods ) {
  static const char shifted[] = "~!@#$%^&*()_+{}|:\"<>?";
  uint8_t ch = key & 0xFF, sc = key >> 8;
  uint8_t m = 0;
  if ( ch == 0 ) {
    if ( sc == 0x03 ) m = MOD_CTRL;                     // Ctrl+2
    else if ( sc == 0x0F ) m = MOD_SHIFT;               // Shift+Tab
    else if ( sc == 0x85 || sc == 0x86 ) sc -= 0x2E;    // F11, F12: scancodes 57h, 58h
  }
  else if ( ch < 0x20 ) {
    // Esc, Backspace, Tab and Enter are keys; the rest is Ctrl+key.
    if ( sc != 0x01 && sc != 0x0E && sc != 0x0F && sc != 0x1C ) m = MOD_CTRL;
  }
  else if ( ( ch >= 'A' && ch <= 'Z' ) || ( ch >= 'a' && ch <= 'z' ) ) {
    // CapsLock on the DOS machine turns Shift around for letters.
    uint8_t upper = ( ch <= 'Z' );
    if ( upper != ( ( BDA_SHIFT & 0x40 ) != 0 ) ) m = MOD_SHIFT;
  }
  else if ( ch < 0x7F && strchr( shifted, ch ) != NULL ) m = MOD_SHIFT;
  *mods = m;
  return sc;
}

// The BIOS key for a key with modifiers held, for the keyboard buffer.
// (With scancodes the BIOS works that out itself.) 0: no such key.
static uint16_t modKey( uint16_t key, uint8_t mods ) {
  uint8_t ch = key & 0xFF, sc = key >> 8;
  if ( !mods ) return key;
  if ( ch ) {
    if ( !( mods & MOD_ALT ) ) return key;
    if ( ch >= '1' && ch <= '9' ) return (uint16_t)( 0x78 + ch - '1' ) << 8;
    if ( ch == '0' ) return 0x8100;
    return key & 0xFF00;                                // Alt+letter: scan code, no character
  }
  if ( sc >= 0x3B && sc <= 0x44 ) {                     // F1-F10
    if ( mods & MOD_ALT )  return (uint16_t)( sc + 0x2D ) << 8;
    if ( mods & MOD_CTRL ) return (uint16_t)( sc + 0x23 ) << 8;
    return (uint16_t)( sc + 0x19 ) << 8;
  }
  if ( mods & MOD_CTRL ) {
    switch ( sc ) {
      case 0x4B: return 0x7300;   case 0x4D: return 0x7400;   case 0x4F: return 0x7500;
      case 0x51: return 0x7600;   case 0x47: return 0x7700;   case 0x49: return 0x8400;
    }
  }
  return key;
}

// Give the running program a key. `key` is the BIOS key (scan code and
// character) without the extra modifiers in `mods`.
static void sendKey( uint16_t key, uint8_t mods ) {
  KeysSent = 4;
  if ( scanActive( ) ) {
    uint8_t m;
    uint8_t sc = keyToScan( key, &m );
    ScanUsed = 1;
    if ( sc ) { scanPress( sc, m | mods ); return; }
    key = modKey( key, mods );                          // no key for it: straight to the buffer,
    scanPut( SCAN_KEY );                                //  in its turn
    scanPut( (uint8_t)key );
    scanPut( (uint8_t)( key >> 8 ) );
    return;
  }
  key = modKey( key, mods );
  if ( key ) bufferKey( key );
}


// Client input filter, shared by the command line and the keystroke feed.
// Speaks just enough telnet (RFC 854) for a stock telnet client: option
// negotiation and subnegotiation are consumed (we refuse every option, but
// acknowledge TIMING-MARK, which telnet sends after an interrupt and waits
// on), Interrupt Process / Break become Ctrl-C and Erase Character becomes
// backspace. Abort ends the running program; Are You There redraws the
// screen in screen mode. Enter can arrive as CR LF, CR NUL or a bare LF; each becomes
// one CR. State carries over between the two callers, so the LF after a
// command's CR is dropped even if the command is already running.
enum { TN_DATA, TN_IAC, TN_OPT, TN_SB, TN_SB_IAC };
#define TN_IAC_BYTE  (255)
#define TN_DONT      (254)
#define TN_DO        (253)
#define TN_WONT      (252)
#define TN_WILL      (251)
#define TN_SB_BYTE   (250)
#define TN_EC        (247)
#define TN_AYT       (246)
#define TN_ABORT     (238)
#define TN_IP        (244)
#define TN_BRK       (243)
#define TN_SE        (240)
#define TN_OPT_TM    (6)
#define TN_OPT_ECHO  (1)
#define TN_OPT_SGA   (3)

static uint8_t TnState = TN_DATA;
static uint8_t TnWillEcho, TnWillSga;   // options we have offered (screen mode)
static uint8_t TnVerb;
static uint8_t LastWasCR;
static uint8_t KillRequested;           // client sent IAC ABORT: end the running program
static uint8_t NeedFull;                // screen mode: send the whole screen again

static int8_t sendAll( const char *buf, uint16_t len );

static void tnReply( uint8_t verb, uint8_t opt ) {
  char r[3];
  r[0] = (char)TN_IAC_BYTE; r[1] = (char)verb; r[2] = (char)opt;
  sendAll( r, 3 );
}

// Returns the byte to act on, or -1 to drop it.
static int16_t inputByte( uint8_t ch ) {
  switch ( TnState ) {
    case TN_IAC:
      TnState = TN_DATA;
      switch ( ch ) {
        case TN_WILL: case TN_WONT: case TN_DO: case TN_DONT:
          TnVerb = ch; TnState = TN_OPT; return -1;
        case TN_SB_BYTE: TnState = TN_SB; return -1;
        case TN_IP: case TN_BRK: LastWasCR = 0; return 0x03;
        case TN_EC: LastWasCR = 0; return 0x08;
        case TN_ABORT: KillRequested = 1; return -1;
        case TN_AYT: NeedFull = 1; return -1;       // "are you there": redraw
      }
      return -1;              // IAC IAC (a literal 0xFF), NOP, AYT, ...
    case TN_OPT:
      TnState = TN_DATA;
      if ( TnVerb == TN_DO ) {
        // A DO for something we offered is just the acknowledgement.
        if ( !( ch == TN_OPT_ECHO && TnWillEcho ) && !( ch == TN_OPT_SGA && TnWillSga ) )
          tnReply( ch == TN_OPT_TM ? TN_WILL : TN_WONT, ch );
      }
      else if ( TnVerb == TN_DONT ) {
        if ( ch == TN_OPT_ECHO && TnWillEcho ) { TnWillEcho = 0; tnReply( TN_WONT, ch ); }
        if ( ch == TN_OPT_SGA && TnWillSga ) { TnWillSga = 0; tnReply( TN_WONT, ch ); }
      }
      else if ( TnVerb == TN_WILL ) tnReply( TN_DONT, ch );
      return -1;
    case TN_SB:
      if ( ch == TN_IAC_BYTE ) TnState = TN_SB_IAC;
      return -1;
    case TN_SB_IAC:
      TnState = ( ch == TN_SE ) ? TN_DATA : TN_SB;
      return -1;
  }
  if ( ch == TN_IAC_BYTE ) { TnState = TN_IAC; return -1; }
  if ( LastWasCR && ( ch == '\n' || ch == 0 ) ) { LastWasCR = 0; return -1; }
  LastWasCR = ( ch == '\r' );
  if ( ch == '\n' ) return '\r';
  if ( ch == 0x7F ) return 0x08;
  return ch;
}


// Counters reported by *kbd.
static uint16_t     DiagKbdCalls, DiagIdleCalls, DiagTickCalls, DiagScans, DiagKeys;

// Terminal key sequences -> BIOS keys. Arrows, Home/End, PgUp/PgDn,
// Ins/Del and F1-F12 arrive as ESC [ ... or ESC O ..., with Shift/Alt/Ctrl
// as a second parameter (xterm style: ESC [ 1 ; 5 C is Ctrl+Right); Alt+key
// as ESC key. A lone ESC is only known to be the Esc key once ~2 ticks pass
// with nothing after it.
enum { VT_NONE, VT_ESC, VT_CSI, VT_SS3 };
static uint8_t      VtState;
static uint8_t      VtParam, VtParam2, VtSemi;
static clockTicks_t VtTime;

static uint16_t csiKey( uint8_t final, uint8_t p ) {
  switch ( final ) {
    case 'A': return 0x4800;
    case 'B': return 0x5000;
    case 'C': return 0x4D00;
    case 'D': return 0x4B00;
    case 'H': return 0x4700;
    case 'F': return 0x4F00;
    case 'Z': return 0x0F00;                          // Shift+Tab
    case 'P': return 0x3B00;                          // F1-F4
    case 'Q': return 0x3C00;
    case 'R': return 0x3D00;
    case 'S': return 0x3E00;
    case '~':
      switch ( p ) {
        case 1: case 7: return 0x4700;
        case 2: return 0x5200;
        case 3: return 0x5300;
        case 4: case 8: return 0x4F00;
        case 5: return 0x4900;
        case 6: return 0x5100;
        case 11: return 0x3B00; case 12: return 0x3C00; case 13: return 0x3D00;
        case 14: return 0x3E00; case 15: return 0x3F00; case 17: return 0x4000;
        case 18: return 0x4100; case 19: return 0x4200; case 20: return 0x4300;
        case 21: return 0x4400; case 23: return 0x8500; case 24: return 0x8600;
      }
  }
  return 0;
}

static void vtFeed( uint8_t c ) {
  uint16_t k;
  DiagKeys++;
  switch ( VtState ) {
    case VT_ESC:
      if ( c == '[' ) { VtState = VT_CSI; VtParam = VtParam2 = VtSemi = 0; return; }
      if ( c == 'O' ) { VtState = VT_SS3; return; }
      VtState = VT_NONE;
      if ( c == 0x1B ) { sendKey( 0x011B, 0 ); VtState = VT_ESC; VtTime = TIMER_GET_CURRENT( ); return; }
      if ( ( c >= '0' && c <= '9' ) || ( c >= 'a' && c <= 'z' ) || ( c >= 'A' && c <= 'Z' ) )
        sendKey( asciiToKey( c ), MOD_ALT );
      else { sendKey( 0x011B, 0 ); sendKey( asciiToKey( c ), 0 ); }
      return;
    case VT_CSI:
      if ( c >= '0' && c <= '9' ) {
        if ( VtSemi ) VtParam2 = VtParam2 * 10 + ( c - '0' );
        else VtParam = VtParam * 10 + ( c - '0' );
        return;
      }
      if ( c == ';' ) { VtSemi = 1; return; }
      VtState = VT_NONE;
      k = csiKey( c, VtParam );
      if ( k ) sendKey( k, VtParam2 ? ( VtParam2 - 1 ) & 7 : 0 );
      return;
    case VT_SS3:
      VtState = VT_NONE;
      k = csiKey( c, 0 );
      if ( k ) sendKey( k, 0 );
      return;
  }
  if ( c == 0x1B ) { VtState = VT_ESC; VtTime = TIMER_GET_CURRENT( ); return; }
  sendKey( asciiToKey( c ), 0 );
}

static void vtTimeout( void ) {
  if ( VtState == VT_ESC && Timer_diff( VtTime, TIMER_GET_CURRENT( ) ) >= 2 ) {
    VtState = VT_NONE;
    sendKey( 0x011B, 0 );
  }
}


// Feed whatever the client typed to the running program.
static void pollInput( void ) {
  Utils::processPackets( );
  tameRtt( );
  if ( !ClientDead && Client != NULL ) {
    uint8_t ch;
    while ( Client->recvDataWaiting( ) ) {
      // Check for room before taking a byte off the socket.
      if ( scanActive( ) ? ( scanFree( ) < SCANQ_KEY ) : ( kbdBufUsed( ) >= KBD_ROOM ) ) break;
      if ( Client->recv( &ch, 1 ) != 1 ) break;
      int16_t c = inputByte( ch );
      if ( c >= 0 ) vtFeed( (uint8_t)c );
    }
    vtTimeout( );
  }
  scanDeliver( );
}


// The client went away while a program runs: end the program, or it waits
// for keys forever and RSHELL never listens again. Once the client has
// closed its side, mTCP sends nothing more (send() wants ESTABLISHED), so
// there is no one left to show output to. Keys it sent before closing are
// still delivered first: `printf 'debug\rq\r' | nc -N` runs to the end.
static void checkClientGone( void ) {
  if ( KillRequested || Client == NULL ) return;
  if ( ClientDead || Client->isClosed( ) ||
       ( Client->isRemoteClosed( ) && !Client->recvDataWaiting( ) &&
         kbdBufUsed( ) == 0 && ScanHead == ScanTail ) ) {
    ClientDead = 1;
    KillRequested = 1;
  }
}


// ---------------------------------------------------------------------------
// Screen mode (*screen): mirror the text screen to the client.
//
// Full-screen programs write video memory directly, so nothing passes
// through INT 29h. Instead, every couple of ticks (when the program checks
// the keyboard via INT 16h, or DOS goes idle via INT 28h) the screen is
// compared with a copy of what the client was last sent, and only the
// changed span of each row goes out: a cursor move, attribute changes as
// SGR codes and the characters as UTF-8 (CP437 -> Unicode), so any modern
// terminal draws box lines and blocks correctly. The client is switched to
// its alternate screen and, for telnet, to character mode.

static uint16_t far *Sent;             // last screen the client was sent
static uint8_t       SentRows, SentCols;
static uint8_t       SentMode;
static uint8_t       ModeNoticeSent;
static uint16_t      SgrAttr;          // attribute the client has now (0xFFFF = unknown)
static uint16_t      LastCurPos;
static uint8_t       LastCurHidden;
static clockTicks_t  LastScan;

#define SKIP_RUN  (6)                  // unchanged cells worth a cursor move (ESC [ n C)

// CP437 glyphs for 0x00-0x1F and 0x7F-0xFF as Unicode code points.
static const uint16_t Cp437Lo[32] = {
  0x0020, 0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022,
  0x25D8, 0x25CB, 0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C,
  0x25BA, 0x25C4, 0x2195, 0x203C, 0x00B6, 0x00A7, 0x25AC, 0x21A8,
  0x2191, 0x2193, 0x2192, 0x2190, 0x221F, 0x2194, 0x25B2, 0x25BC };
static const uint16_t Cp437Hi[129] = {
  0x2302,
  0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
  0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
  0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
  0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
  0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
  0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
  0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
  0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
  0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
  0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
  0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
  0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
  0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
  0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
  0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
  0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x0020 };

// CGA color order (blue=1, red=4) -> ANSI order (red=1, blue=4).
static const uint8_t AnsiColor[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };

static void scrBytes( const char *p, uint16_t n ) {
  while ( n-- ) {
    if ( OutLen >= sizeof( OutBuf ) ) flushOut( 0 );
    OutBuf[OutLen++] = *p++;
  }
}
static void scrStr( const char *p ) { scrBytes( p, strlen( p ) ); }

static void scrGlyph( uint8_t ch ) {
  if ( OutLen + 3 > sizeof( OutBuf ) ) flushOut( 0 );
  if ( ch >= 0x20 && ch < 0x7F ) { OutBuf[OutLen++] = ch; return; }
  uint16_t u = ( ch < 0x20 ) ? Cp437Lo[ch] : Cp437Hi[ch - 0x7F];
  if ( u < 0x80 ) OutBuf[OutLen++] = (char)u;
  else if ( u < 0x800 ) {
    OutBuf[OutLen++] = (char)( 0xC0 | ( u >> 6 ) );
    OutBuf[OutLen++] = (char)( 0x80 | ( u & 0x3F ) );
  }
  else {
    OutBuf[OutLen++] = (char)( 0xE0 | ( u >> 12 ) );
    OutBuf[OutLen++] = (char)( 0x80 | ( ( u >> 6 ) & 0x3F ) );
    OutBuf[OutLen++] = (char)( 0x80 | ( u & 0x3F ) );
  }
}

// Decimal number, the way the escape sequences want it. (sprintf costs
// about a millisecond per call on an 8086, and a redraw makes hundreds.)
static void scrNum( uint8_t n ) {
  if ( OutLen + 3 > sizeof( OutBuf ) ) flushOut( 0 );
  if ( n >= 100 ) { OutBuf[OutLen++] = '0' + n / 100; n %= 100; OutBuf[OutLen++] = '0' + n / 10; n %= 10; }
  else if ( n >= 10 ) { OutBuf[OutLen++] = '0' + n / 10; n %= 10; }
  OutBuf[OutLen++] = '0' + n;
}

static void scrGoto( uint8_t row, uint8_t col ) {
  scrBytes( "\x1b[", 2 );
  scrNum( row + 1 );
  if ( col ) { scrBytes( ";", 1 ); scrNum( col + 1 ); }
  scrBytes( "H", 1 );
}

static void scrAttr( uint8_t a, uint8_t mono ) {
  if ( mono ) {
    // MDA: 0x70 reverse, x1 underline, bit 3 bright, 0x00/0x08/0x80 hidden.
    uint8_t fg = a & 7, bg = ( a >> 4 ) & 7;
    scrBytes( "\x1b[0", 3 );
    if ( bg == 7 && fg == 0 ) scrBytes( ";7", 2 );
    else if ( fg == 0 ) scrBytes( ";8", 2 );
    else if ( fg == 1 ) scrBytes( ";4", 2 );
    if ( a & 8 ) scrBytes( ";1", 2 );
  }
  else {
    // Only what changed: a highlighted letter in a menu is a new foreground
    // on the same background. (Bright is the 90-97 range, so nothing needs
    // resetting.)
    uint8_t diff = ( SgrAttr > 0xFF ) ? 0xFF : ( (uint8_t)SgrAttr ^ a );
    scrBytes( "\x1b[", 2 );
    if ( ( diff & 0x0F ) || !( diff & 0x70 ) ) {
      scrNum( AnsiColor[a & 7] + ( ( a & 8 ) ? 90 : 30 ) );
      if ( diff & 0x70 ) scrBytes( ";", 1 );
    }
    if ( diff & 0x70 ) scrNum( AnsiColor[( a >> 4 ) & 7] + 40 );
  }
  scrBytes( "m", 1 );
  SgrAttr = a;
}

// Compare the screen with what the client has and send the difference.
// force: scan even if the last scan was recent.
static void scanScreen( uint8_t force ) {
  clockTicks_t now = TIMER_GET_CURRENT( );
  // Every other tick; every tick for a few scans after a keystroke, so that
  // what was typed shows up without the wait.
  if ( !force && Timer_diff( LastScan, now ) < ( KeysSent ? 1 : 2 ) ) return;
  LastScan = now;
  if ( KeysSent ) KeysSent--;
  DiagScans++;
  if ( Sent == NULL || ClientDead ) return;

  uint8_t mode = *(uint8_t far *)MK_FP( 0x40, 0x49 );
  if ( mode > 3 && mode != 7 ) {
    if ( !ModeNoticeSent ) {
      scrStr( "\x1b[0m\x1b[2J\x1b[H[RSHELL: graphics mode - nothing to show until text mode returns]" );
      flushOut( 0 );
      ModeNoticeSent = 1;
    }
    NeedFull = 1;
    return;
  }
  ModeNoticeSent = 0;
  uint8_t mono = ( mode == 7 );
  uint8_t stride = *(uint8_t far *)MK_FP( 0x40, 0x4A );   // columns in video memory
  uint8_t cols = ( stride > SentCols ) ? SentCols : stride;
  uint8_t rows = SentRows;
  uint16_t far *base = (uint16_t far *)MK_FP( mono ? 0xB000 : 0xB800,
                                              *(uint16_t far *)MK_FP( 0x40, 0x4E ) );

  if ( mode != SentMode ) { NeedFull = 1; SentMode = mode; }
  if ( NeedFull ) {
    _fmemset( Sent, 0xFF, (uint16_t)SentRows * SentCols * 2 );
    scrStr( "\x1b[0m\x1b[2J" );
    SgrAttr = 0xFFFF;
    NeedFull = 0;
  }

  uint8_t drew = 0;
  for ( uint8_t r = 0; r < rows; r++ ) {
    uint16_t far *v = base + (uint16_t)r * stride;
    uint16_t far *sp = Sent + (uint16_t)r * SentCols;
    uint16_t first = ScrFirstDiff( v, sp, cols );
    if ( first >= cols ) continue;
    uint16_t last = ScrLastDiff( v, sp, cols );
    scrGoto( r, (uint8_t)first );
    uint16_t c = first;
    uint16_t same = 0;                  // unchanged cells to resend from here
    while ( c <= last ) {
      uint16_t cell = v[c];
      if ( same ) same--;
      else if ( c < last && cell == sp[c] ) {
        // A stretch the client already has: step over it if that is
        // shorter than sending it again. (The cell at `last` differs.)
        same = ScrFirstDiff( v + c, sp + c, last - c );
        if ( same >= SKIP_RUN ) {
          scrBytes( "\x1b[", 2 );
          scrNum( (uint8_t)same );
          scrBytes( "C", 1 );
          c += same;
          same = 0;
          continue;
        }
        same--;
      }
      sp[c] = cell;
      uint8_t a = cell >> 8;
      if ( a != SgrAttr ) scrAttr( a, mono );
      scrGlyph( (uint8_t)cell );
      c++;
    }
    drew = 1;
  }

  uint8_t page = *(uint8_t far *)MK_FP( 0x40, 0x62 );
  uint16_t pos = *(uint16_t far *)MK_FP( 0x40, 0x50 + ( page & 7 ) * 2 );
  uint8_t hidden = ( *(uint16_t far *)MK_FP( 0x40, 0x60 ) & 0x2000 ) != 0;
  if ( drew || pos != LastCurPos ) {
    scrGoto( pos >> 8, (uint8_t)pos );
    LastCurPos = pos;
  }
  if ( hidden != LastCurHidden ) {
    scrStr( hidden ? "\x1b[?25l" : "\x1b[?25h" );
    LastCurHidden = hidden;
  }
  if ( OutLen ) flushOut( 0 );
}

// Automatic screen mode: while a command runs normally, everything in the
// pane area of the screen was drawn by us from Shadow. If video memory
// there differs (and no pane redraw is pending), or the video mode changed,
// the program is drawing on the screen itself: switch to screen mode.
static clockTicks_t LastAutoCheck;
static void enterScreenMode( void );

static void autoCheck( void ) {
  if ( !AutoScreen || ScreenMode || Sent == NULL ) return;
  clockTicks_t now = TIMER_GET_CURRENT( );
  if ( Timer_diff( LastAutoCheck, now ) < 3 ) return;
  LastAutoCheck = now;
  uint8_t changed = ( *(uint8_t far *)MK_FP( 0x40, 0x49 ) != OrigMode );
  if ( !changed && !PaneDirty ) {
    for ( uint8_t r = 0; r < PaneH && !changed; r++ )
      if ( ScrFirstDiff( Video + ( r + 1 ) * ScrCols + 1, &SH( r, 0 ), PaneW ) < PaneW ) changed = 1;
  }
  if ( changed ) enterScreenMode( );
}

// INT 16h: the running program is checking for (or waiting on) a key.
static clockTicks_t LastService;       // when a hook the program called last did the rounds

static void killChild( void );

void hookKbd( void ) {
  dbgCount( 5 );
  // Programs ask for keys in tight loops, and DOS checks the keyboard while
  // it writes. Unless something came in from the network or keys are still
  // on their way to the program, once a tick is enough.
  clockTicks_t now = TIMER_GET_CURRENT( );
  if ( now == LastService && Buffer_first == Buffer_next && ScanHead == ScanTail ) return;
  LastService = now;
  DiagKbdCalls++;
  if ( !ScreenMode ) {
    if ( OutLen && Timer_diff( BatchStart, now ) > 3 ) flushOut( 0 );
    pollInput( );
    autoCheck( );
  }
  else {
    pollInput( );
    scanScreen( 0 );
  }
  checkClientGone( );
  if ( KillRequested ) killChild( );
}


// Output is batched: one TCP segment per line was the main cost of a long
// listing (each segment needs an ACK before its buffer is reused). A batch
// goes out when the buffer fills, at a newline once a tick has passed since
// the last send, after ~3 ticks regardless, and whenever DOS goes idle.
// Scrolling only marks the pane dirty; it is redrawn once per batch.
//
// Most characters never get here: a printable one that fits on the line
// and in an open batch is handled by Int29Tramp itself (HOOKS.ASM), which
// does just what the code below would do for it.
void hookOut( unsigned ch ) {
  dbgCount( 1 );
  dbg( 2, 'a' );
  PaneScrolled = 0;
  panePutc( (char)ch );
  dbg( 2, 'b' );
  if ( PaneScrolled ) {
    PaneDirty = 1;
  }
  else if ( CurCol && !PaneDirty ) {
    VidLast[CurCol - 1] = ShLast[CurCol - 1];
  }
  clockTicks_t now = TIMER_GET_CURRENT( );
  if ( OutLen == 0 ) BatchStart = now;
  OutBuf[OutLen++] = (char)ch;
  if ( OutLen >= sizeof( OutBuf ) || Timer_diff( BatchStart, now ) > 3 ||
       ( ch == '\n' && Timer_diff( LastFlush, now ) >= 2 ) ) {
    dbg( 2, 'f' );
    flushOut( 0 );
    dbg( 2, 'p' );
    pollInput( );
  }
  dbg( 2, 'z' );
}


void hookIdle( void ) {
  dbgCount( 3 );
  dbg( 4, 'a' );
  if ( !ScreenMode && ( OutLen || PaneDirty ) ) flushOut( 1 );
  dbg( 4, 'p' );
  DiagIdleCalls++;
  LastService = TIMER_GET_CURRENT( );
  pollInput( );
  if ( ScreenMode ) scanScreen( 0 ); else autoCheck( );
  checkClientGone( );
  if ( KillRequested ) killChild( );
  dbg( 4, 'z' );
}


// INT 08h, after the BIOS has had its tick and with interrupts on: for a
// program that gives the hooks above no turns. EDIT with a menu open is
// one - it waits for its own INT 9 handler and calls nobody - and so is
// anything that reads the keyboard port and never asks DOS or the BIOS.
// Stays out of the way while the program does call us.
static uint8_t far *DosErrorMode;      // DOS critical error flag; InDOS is the next byte

void hookTick( void ) {
  clockTicks_t now = TIMER_GET_CURRENT( );
  if ( Timer_diff( LastService, now ) < 2 ) return;
  _disable( );
  uint8_t busy = picInService( );
  _enable( );
  if ( busy ) return;                   // the tick interrupted another interrupt handler
  DiagTickCalls++;
  if ( !ScreenMode && ( OutLen ? Timer_diff( BatchStart, now ) > 3 : PaneDirty ) ) flushOut( 1 );
  pollInput( );
  if ( ScreenMode ) scanScreen( 0 ); else autoCheck( );
  checkClientGone( );
  // Ending a program in the middle of a DOS call is for the hooks DOS
  // itself calls, which know where it stands.
  if ( KillRequested && DosErrorMode[1] == 0 ) killChild( );
}


static uint8_t SavedSleep;
static uint8_t HookedScreen;     // hooks went in for an explicit *screen


// Ending the running program from here (the client asked: telnet ABORT).
// Its interrupt handlers go first: every vector back to what it was before
// the command started, and the hardware a program may have left busy quiet.
// Then DOS ends it and everything between it and us (KillRun, HOOKS.ASM).
extern "C" {
  void KillRun( void );
  extern uint16_t __far KillList[16];
  extern uint16_t __far KillCount;
  extern uint16_t __far KillPsp;
}
#pragma aux KillRun "*" aborts
#pragma aux KillList "*"
#pragma aux KillCount "*"
#pragma aux KillPsp "*"

static uint32_t far *IvtSave;          // interrupt vectors before the command
static uint8_t       Killed;

// The programs (PSPs) in DOS's memory chain. Returns how many there are,
// which may be more than fit in the list.
static uint16_t FirstMcb;

static uint8_t pspList( uint16_t *list, uint8_t max ) {
  uint8_t n = 0;
  uint16_t m = FirstMcb;
  for ( uint16_t guard = 0; guard < 500; guard++ ) {
    uint8_t far *p = (uint8_t far *)MK_FP( m, 0 );
    if ( p[0] != 'M' && p[0] != 'Z' ) break;
    if ( *(uint16_t far *)( p + 1 ) == m + 1 ) {      // a block that owns itself is a PSP
      if ( n < max ) list[n] = m + 1;
      n++;
    }
    if ( p[0] == 'Z' ) break;
    m += *(uint16_t far *)( p + 3 ) + 1;
  }
  return n;
}

#define OLD_PSPS  (32)
#define KILL_MAX  (16)
static uint16_t OldPsp[OLD_PSPS];      // the programs in memory before the command
static uint8_t  OldPspCount;

static void killChild( void ) {
  KillRequested = 0;
  if ( IvtSave == NULL || *DosErrorMode ) return;   // not during "Abort, Retry, Fail?"
  if ( OldPspCount > OLD_PSPS ) return;             // could not tell old from new

  // Everything that was not in memory before the command started goes: the
  // program, the COMMAND.COM that ran it, and whatever else is in between.
  // (Following parents does not get there: COMMAND.COM is its own parent.)
  union REGS r;
  r.h.ah = 0x51;
  intdos( &r, &r );
  uint16_t cur = r.x.bx;
  uint16_t now[OLD_PSPS + KILL_MAX];
  uint8_t  count = pspList( now, OLD_PSPS + KILL_MAX );
  if ( count > OLD_PSPS + KILL_MAX ) return;
  uint16_t n = 0;
  uint8_t  curIsNew = 0;
  while ( count-- ) {                               // highest first: children before parents
    uint16_t p = now[count];
    uint8_t  old = 0;
    for ( uint8_t i = 0; i < OldPspCount; i++ ) if ( OldPsp[i] == p ) old = 1;
    if ( old ) continue;
    if ( n == KILL_MAX ) return;
    KillList[n++] = p;
    if ( p == cur ) curIsNew = 1;
  }
  if ( !curIsNew ) return;                          // a TSR is in control, or nothing is running yet
  KillCount = n;
  KillPsp = _psp;
  Killed = 1;

  _disable( );
  _fmemcpy( MK_FP( 0, 0 ), IvtSave, 1024 );
  _enable( );
  outp( 0x61, inp( 0x61 ) & 0xFC );                 // speaker off
  outp( 0x43, 0x36 ); outp( 0x40, 0 ); outp( 0x40, 0 );   // timer back to 18.2 Hz
  uint8_t far *mouse = (uint8_t far *)_dos_getvect( 0x33 );
  if ( mouse != NULL && *mouse != 0xCF ) {          // drop the program's mouse handler
    r.x.ax = 0;
    int86( 0x33, &r, &r );
  }
  KillRun( );
}


static void hooksInstall( void ) {
  // mTCP calls INT 28h / INT 2Fh-1680 when idle. Inside our hooks DOS is
  // busy, so telling TSRs "DOS is idle" there is unsafe. Turn that off.
  SavedSleep = mTCP_sleepCallEnabled;
  mTCP_sleepCallEnabled = 0;
  HookedScreen = ScreenMode;
  LastAutoCheck = LastService = TIMER_GET_CURRENT( );
  OutLen = 0;
  ClientDead = 0;
  LastFlush = TIMER_GET_CURRENT( );
  ScanHead = ScanTail = 0;
  ScanE0 = ScanUsed = ScanWaiting = KeysSent = 0;
  KillRequested = Killed = 0;
  OldPspCount = pspList( OldPsp, OLD_PSPS );
  DiagKbdCalls = DiagIdleCalls = DiagTickCalls = DiagScans = DiagKeys = DiagSims = 0;
  Int9AtStart = (void far *)_dos_getvect( 0x09 );
  InHook = 1;
  _disable( );
  if ( IvtSave ) _fmemcpy( IvtSave, MK_FP( 0, 0 ), 1024 );
  Old29 = _dos_getvect( 0x29 );
  Old28 = _dos_getvect( 0x28 );
  Old16 = _dos_getvect( 0x16 );
  // Screen mode leaves INT 29h alone so DOS output lands on the real screen.
  Pass29 = 0;
  if ( Hook29 && !ScreenMode ) _dos_setvect( 0x29, (void (__interrupt __far *)())Int29Tramp );
  if ( Hook28 ) _dos_setvect( 0x28, (void (__interrupt __far *)())Int28Tramp );
  _dos_setvect( 0x16, (void (__interrupt __far *)())Int16Tramp );
  if ( HookTick ) {
    OldTick = _dos_getvect( 0x08 );
    _dos_setvect( 0x08, (void (__interrupt __far *)())Int08Tramp );
  }
  _enable( );
  for ( uint8_t i = 1; i < 6; i++ ) dbg( i, '-' );
  dbg( 0, 'I' );
}


static void hooksRemove( void ) {
  _disable( );
  if ( Hook29 && !HookedScreen ) _dos_setvect( 0x29, Old29 );
  if ( Hook28 ) _dos_setvect( 0x28, Old28 );
  _dos_setvect( 0x16, Old16 );
  if ( HookTick ) _dos_setvect( 0x08, OldTick );
  Pass29 = 0;
  if ( Killed ) {
    // DOS left the last program's Ctrl-C and critical error vectors behind.
    for ( uint8_t v = 0x22; v <= 0x24; v++ ) *(uint32_t far *)MK_FP( 0, v * 4 ) = IvtSave[v];
  }
  _enable( );
  dbg( 0, 'R' );
  InHook = 0;
  mTCP_sleepCallEnabled = SavedSleep;
  if ( ScanUsed ) {
    // No key is really held down. Scancodes still queued when the program
    // ended would have released Shift, Ctrl or Alt.
    BDA_SHIFT &= 0xF0;
    *(uint8_t far *)MK_FP( 0x40, 0x18 ) &= 0xFC;
  }
  ScanHead = ScanTail = 0;
  flushOut( 1 );
}


// Run "COMSPEC /C cmd" with our own EXEC call. (Watcom's system() left the
// previous, longer command's tail behind in the child's command line.)
extern "C" int DosExec( char far *path, void far *paramBlock );
#pragma aux DosExec "*" parm [dx ax] [cx bx] value [ax]

struct ExecBlock {
  uint16_t   envSeg;      // 0 = copy of ours
  char far  *tail;
  void far  *fcb1;
  void far  *fcb2;
};

static char      ExecTail[128];
static ExecBlock Exec;

// Returns 0 on success, else a DOS error (2 = COMSPEC not found, 8 = memory).
static int runShell( const char *cmd ) {
  static char comspec[80];
  char *cs = getenv( "COMSPEC" );
  strncpy( comspec, cs ? cs : "C:\\COMMAND.COM", sizeof( comspec ) - 1 );

  // DOS copies all 128 bytes into the child's PSP, and COMMAND.COM reads
  // past the CR up to a NUL, so clear out the previous command first.
  memset( ExecTail, 0, sizeof( ExecTail ) );
  uint16_t len = *cmd ? sprintf( ExecTail + 1, " /C %.120s", cmd ) : 0;   // "": interactive
  ExecTail[0] = (char)len;
  ExecTail[len + 1] = '\r';

  Exec.envSeg = 0;
  Exec.tail = ExecTail;
  Exec.fcb1 = MK_FP( _psp, 0x5C );
  Exec.fcb2 = MK_FP( _psp, 0x6C );

  _heapmin( );
  return DosExec( comspec, &Exec );
}


static void reportExecError( int err ) {
  const char *why = ( err == 2 ) ? "COMSPEC not found" :
                    ( err == 8 ) ? "not enough memory" : "EXEC failed";
  paneMsg( ATTR_ERR, "Could not run COMMAND.COM: %s (error %d)", why, err );
  char buf[80];
  sprintf( buf, "RSHELL: could not run COMMAND.COM: %s (error %d)\r\n", why, err );
  sendStr( buf );
}


static void telnetCharMode( uint8_t on ) {
  static const char onSeq[]  = { (char)TN_IAC_BYTE, (char)TN_WILL, TN_OPT_ECHO,
                                 (char)TN_IAC_BYTE, (char)TN_WILL, TN_OPT_SGA };
  static const char offSeq[] = { (char)TN_IAC_BYTE, (char)TN_WONT, TN_OPT_ECHO,
                                 (char)TN_IAC_BYTE, (char)TN_WONT, TN_OPT_SGA };
  sendAll( on ? onSeq : offSeq, 6 );
  TnWillEcho = TnWillSga = on;
}

// Client side of screen mode: telnet character mode and the terminal's
// alternate screen, plus a fresh scan state. Safe inside a hook.
static void screenStart( void ) {
  telnetCharMode( 1 );
  sendStr( "\x1b[?1049h" );
  ScreenMode = 1;
  NeedFull = 1;
  SentMode = *(uint8_t far *)MK_FP( 0x40, 0x49 );
  ModeNoticeSent = 0;
  LastCurPos = 0xFFFF;
  LastCurHidden = 0xFF;
  LastScan = TIMER_GET_CURRENT( );
  VtState = VT_NONE;
}

static void screenStop( void ) {
  scanScreen( 1 );                      // the program's final screen
  ScreenMode = 0;
  sendStr( "\x1b[0m\x1b[?25h\x1b[?1049l" );
  telnetCharMode( 0 );
}

// Called from a hook when a running command turns out to be full-screen.
static void enterScreenMode( void ) {
  PaneDirty = 0;                        // never redraw the pane over the program
  if ( OutLen ) flushOut( 0 );          // line output so far, as text
  Pass29 = 1;                           // DOS output now reaches the real screen
  screenStart( );
  scanScreen( 1 );
}

// Tidy up the DOS side after a child, whatever it did to the screen.
static void afterChild( int rc ) {
  uint8_t cols;
  if ( biosGetMode( &cols ) != OrigMode ) biosSetMode( OrigMode );
  biosSetCursorShape( 0x2000 );
  CtrlBreakDetected = 0;
  // Drop keystrokes the child did not consume.
  *(uint16_t far *)MK_FP( 0x40, 0x1A ) = *(uint16_t far *)MK_FP( 0x40, 0x1C );
  setStatus( ClientDesc );
  repaint( );
  if ( rc ) reportExecError( rc );
  if ( Killed ) {
    paneMsg( ATTR_INFO, "*** Program ended by the client" );
    sendStr( "\r\nRSHELL: program ended.\r\n" );
  }
}

static void runCommandLive( const char *cmd ) {

  setStatus( "Running..." );
  drawFrame( );
  biosSetCursorPos( ScrRows - 1, 0 );

  hooksInstall( );
  int rc = runShell( cmd );
  hooksRemove( );
  if ( ScreenMode ) screenStop( );      // it switched to screen mode by itself
  afterChild( rc );
}


static void sendLine( const char *fmt, ... );

// *screen [cmd]: run cmd (or an interactive COMMAND.COM) in screen mode
// from the start.
static void runCommandScreen( const char *cmd ) {

  if ( Sent == NULL ) {
    sendLine( "RSHELL: not enough memory for screen mode" );
    return;
  }
  paneMsg( ATTR_INFO, "*** Screen mode: %s", *cmd ? cmd : "COMMAND.COM (type EXIT to return)" );

  // Give the program a clean screen and a visible cursor, like a prompt would.
  uint8_t cols;
  biosSetMode( biosGetMode( &cols ) );
  biosSetCursorShape( OrigCursor );

  screenStart( );
  hooksInstall( );
  int rc = runShell( cmd );
  hooksRemove( );
  screenStop( );
  afterChild( rc );
}


// ---------------------------------------------------------------------------
// File capture (-file): stdout only, sent when the command finishes.

static void runCommandFile( const char *cmd ) {

  char full[160];
  uint8_t redirected = !hasRedirect( cmd );

  if ( redirected ) {
    unlink( TmpFile );
    sprintf( full, "%s > %s", cmd, TmpFile );
  }
  else {
    strcpy( full, cmd );
  }

  setStatus( "Running..." );
  drawFrame( );

  // Park the cursor out of the pane in case the child prints to stderr.
  biosSetCursorPos( ScrRows - 1, 0 );
  biosSetCursorShape( OrigCursor );

  int rc = runShell( full );

  // The child may have changed video mode or drawn all over the screen.
  uint8_t cols;
  if ( biosGetMode( &cols ) != OrigMode ) biosSetMode( OrigMode );
  biosSetCursorShape( 0x2000 );
  CtrlBreakDetected = 0;

  setStatus( ClientDesc );
  repaint( );

  if ( rc ) {
    reportExecError( rc );
    return;
  }

  if ( !redirected ) return;

  int fd = open( TmpFile, O_RDONLY | O_BINARY );
  if ( fd < 0 ) return;

  static char fileBuf[512];
  int n;
  while ( (n = read( fd, fileBuf, sizeof( fileBuf ) )) > 0 ) {
    for ( int i = 0; i < n; i++ ) panePutc( fileBuf[i] );
    drawPane( );
    if ( sendAll( fileBuf, n ) ) break;
  }
  close( fd );
  unlink( TmpFile );
}


// ---------------------------------------------------------------------------
// Diagnostics (built-in, no child program): *mcb and *info

static void sendLine( const char *fmt, ... ) {
  char buf[120];
  va_list ap;
  va_start( ap, fmt );
  vsprintf( buf, fmt, ap );
  va_end( ap );
  panePuts( buf, ATTR_TEXT );
  panePutc( '\n' );
  strcat( buf, "\r\n" );
  sendStr( buf );
}


static uint16_t firstMcb( void ) {
  union REGS r;
  struct SREGS sr;
  r.h.ah = 0x52;
  intdosx( &r, &r, &sr );
  return *(uint16_t far *)MK_FP( sr.es, r.x.bx - 2 );
}


// Which DOS block holds this segment? Returns the MCB segment, or 0.
static uint16_t mcbFor( uint16_t seg, uint16_t *owner ) {
  uint16_t m = firstMcb( );
  for ( int guard = 0; guard < 500; guard++ ) {
    uint8_t far *p = (uint8_t far *)MK_FP( m, 0 );
    uint16_t size = *(uint16_t far *)(p + 3);
    if ( seg > m && seg <= m + size ) {
      *owner = *(uint16_t far *)(p + 1);
      return m;
    }
    if ( p[0] != 'M' ) break;
    m = m + size + 1;
  }
  *owner = 0xFFFF;
  return 0;
}


static void cmdMcb( void ) {
  _heapmin( );   // same state a child sees
  sendLine( "MCB   Owner  Paras   Bytes  Name   (after _heapmin; our PSP %04X)", _psp );
  uint16_t m = firstMcb( );
  for ( int guard = 0; guard < 500; guard++ ) {
    uint8_t far *p = (uint8_t far *)MK_FP( m, 0 );
    uint16_t owner = *(uint16_t far *)(p + 1);
    uint16_t size  = *(uint16_t far *)(p + 3);
    char name[9];
    for ( int i = 0; i < 8; i++ ) {
      char c = p[8 + i];
      name[i] = ( c >= 0x20 && c < 0x7F ) ? c : 0;
      if ( !c ) break;
    }
    name[8] = 0;
    sendLine( "%04X  %04X  %5u %7lu  %-8s%s%s", m, owner, size, (uint32_t)size * 16,
              owner == 0 ? "(free)" : name,
              owner == _psp ? " <- RSHELL" : "",
              ( p[0] != 'M' && p[0] != 'Z' ) ? " BAD MCB" : "" );
    if ( p[0] != 'M' ) break;
    m = m + size + 1;
  }
}


static void cmdInfo( void ) {
  void far *probe = malloc( 16 );
  struct { const char *what; uint16_t seg; } items[4];
  items[0].what = "PSP";             items[0].seg = _psp;
  items[1].what = "DGROUP (SS)";     items[1].seg = FP_SEG( (void far *)&CmdLen );
  items[2].what = "client socket";   items[2].seg = FP_SEG( (void far *)Client );
  items[3].what = "heap probe";      items[3].seg = FP_SEG( probe );
  _heapmin( );
  for ( int i = 0; i < 4; i++ ) {
    uint16_t owner;
    uint16_t m = mcbFor( items[i].seg, &owner );
    sendLine( "%-14s seg %04X  in MCB %04X owner %04X%s", items[i].what, items[i].seg, m, owner,
              owner == _psp ? "" : "  <-- NOT OURS" );
  }
  free( probe );
}


extern uint32_t Packets_sent, Packets_send_errs, Packets_dropped, Packets_received;

static void cmdStats( void ) {
  sendLine( "ticks %lu  (18.2/s)  pending sent %u outgoing %u",
            (uint32_t)TIMER_GET_CURRENT( ), Tcp::Pending_Sent, Tcp::Pending_Outgoing );
  sendLine( "pkt  sent %lu  send errs %lu  rcvd %lu  rcv dropped (no buffer) %lu  low free %u",
            Packets_sent, Packets_send_errs, Packets_received, Packets_dropped,
            (unsigned)Buffer_lowFreeCount );
  sendLine( "tcp  sent %lu  rcvd %lu  retransmitted %lu  seq/ack errs %lu  no space %lu  csum errs %lu",
            Tcp::Packets_Sent, Tcp::Packets_Received, Tcp::Packets_Retransmitted,
            Tcp::Packets_SeqOrAckError, Tcp::Packets_DroppedNoSpace, Tcp::ChecksumErrors );
  if ( Client ) {
    sendLine( "sock SRTT %u ticks  RTT dev %u  remote window %u",
              Client->SRTT, Client->RTT_deviation, Client->remoteWindow );
  }
}


// *heap: list the far heap blocks (finds what keeps memory resident).
static void cmdHeap( void ) {
  _heapmin( );
  struct _heapinfo h;
  h._pentry = NULL;
  uint32_t used = 0, freeb = 0;
  int rc;
  while ( (rc = _heapwalk( &h )) == _HEAPOK ) {
    sendLine( "%Fp %6u %s", h._pentry, h._size, h._useflag == _USEDENTRY ? "used" : "FREE" );
    if ( h._useflag == _USEDENTRY ) used += h._size; else freeb += h._size;
  }
  sendLine( "used %lu  free %lu  (walk rc %d)", used, freeb, rc );
}


// *bench: time each stage of the console output path, in BIOS ticks
// (18.2/s), over 50 lines of 40 characters.
static uint32_t ticksNow( void ) { return *(volatile uint32_t far *)MK_FP( 0x40, 0x6C ); }

static void benchLines( uint8_t viaInt29 ) {
  union REGS r;
  for ( uint8_t l = 0; l < 50; l++ ) {
    for ( uint8_t c = 0; c < 40; c++ ) {
      char ch = ( c < 38 ) ? 'a' + (l + c) % 26 : ( c == 38 ? '\r' : '\n' );
      if ( viaInt29 ) { r.h.al = ch; int86( 0x29, &r, &r ); }
      else panePutc( ch );
    }
  }
}

static void cmdBench( void ) {
  uint32_t t;
  uint16_t i;
  static const char line[] = "......................................\r\n";

  t = ticksNow( ); for ( i = 0; i < 50; i++ ) drawPane( );
  sendLine( "drawPane x50:            %lu ticks", ticksNow( ) - t );

  t = ticksNow( ); benchLines( 0 );
  sendLine( "panePutc 50 lines:       %lu ticks", ticksNow( ) - t );
  drawPane( );

  t = ticksNow( ); for ( i = 0; i < 500; i++ ) Utils::processPackets( );
  sendLine( "processPackets x500:     %lu ticks", ticksNow( ) - t );

  t = ticksNow( ); for ( i = 0; i < 50; i++ ) sendAll( line, sizeof( line ) - 1 );
  sendLine( "sendAll 40 bytes x50:    %lu ticks", ticksNow( ) - t );

  t = ticksNow( ); for ( i = 0; i < 5; i++ ) sendAll( line, sizeof( line ) - 1 );
  t = ticksNow( ); for ( i = 0; i < 50; i++ ) { char b[400]; memset( b, '.', 398 ); b[398]='\r'; b[399]='\n'; sendAll( b, 400 ); }
  sendLine( "sendAll 400 bytes x50:   %lu ticks", ticksNow( ) - t );

  // Screen mode compare: a full unchanged 80x25 screen, 50 times.
  {
    uint16_t far *scr = (uint16_t far *)MK_FP( IsMono ? 0xB000 : 0xB800, 0 );
    uint16_t far *cp = (uint16_t far *)_fmalloc( 4000 );
    if ( cp ) {
      _fmemcpy( cp, scr, 4000 );
      uint16_t hits = 0;
      t = ticksNow( );
      for ( i = 0; i < 50; i++ )
        for ( uint8_t r = 0; r < 25; r++ )
          if ( ScrFirstDiff( scr + r * 80, cp + r * 80, 80 ) < 80 ) hits++;
      sendLine( "screen compare x50:      %lu ticks (%u rows differed)", ticksNow( ) - t, hits );
      _ffree( cp );
    }
  }

  // Full hook path (INT 29h -> trampoline -> pane + batched send).
  hooksInstall( );
  t = ticksNow( ); benchLines( 1 );
  hooksRemove( );
  sendLine( "INT 29h hooked 50 lines: %lu ticks", ticksNow( ) - t );

  // Native DOS/BIOS console output for comparison (scribbles on the screen).
  t = ticksNow( ); benchLines( 1 );
  uint32_t native = ticksNow( ) - t;
  repaint( );
  sendLine( "INT 29h native 50 lines: %lu ticks", native );
}


// *recv <file> <size>: upload a file over the session. RSHELL answers
// "READY", the client sends exactly <size> raw bytes, RSHELL answers
// "OK <n> bytes sum <hex>" (16-bit sum of all bytes) or an error. The data
// goes to a temp file in the same directory and replaces <file> only once
// all of it has arrived, so a failed upload leaves the old file alone.
// Overwriting the running RSHELL.EXE is fine: DOS has it loaded already.
static void cmdRecv( char *args ) {
  char name[80], tmp[80];
  uint32_t size;
  char *sp = strchr( args, ' ' );
  if ( sp == NULL || (sp - args) >= (int)sizeof( name ) ) {
    sendLine( "usage: *recv <file> <size>" );
    return;
  }
  memcpy( name, args, sp - args );
  name[sp - args] = 0;
  size = strtoul( sp + 1, NULL, 10 );

  // Temp file next to the target.
  strcpy( tmp, name );
  char *base = tmp;
  for ( char *q = tmp; *q; q++ ) if ( *q == '\\' || *q == ':' ) base = q + 1;
  strcpy( base, "RSHUP.$$$" );

  int fd = open( tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0666 );
  if ( fd < 0 ) {
    sendLine( "RSHELL: cannot create %s", tmp );
    return;
  }

  // The command line ended at its CR. Swallow the LF (or NUL) that usually
  // follows so it does not become the first byte of the file. The client
  // sends no data before READY, so anything else here is a protocol error.
  if ( LastWasCR ) {
    clockTicks_t t0 = TIMER_GET_CURRENT( );
    while ( !Client->recvDataWaiting( ) && Timer_diff( t0, TIMER_GET_CURRENT( ) ) < 9 )
      Utils::processPackets( );
    uint8_t c;
    if ( Client->recvDataWaiting( ) ) Client->recv( &c, 1 );
    LastWasCR = 0;
  }

  paneMsg( ATTR_INFO, "*** Receiving %s (%lu bytes)", name, size );
  sendStr( "READY\r\n" );

  static uint8_t buf[1024];
  uint32_t got = 0;
  uint16_t sum = 0;
  uint8_t  failed = 0;
  clockTicks_t lastData = TIMER_GET_CURRENT( );
  clockTicks_t lastShow = lastData;

  while ( got < size ) {
    Utils::processPackets( );
    tameRtt( );
    uint16_t want = ( size - got > sizeof( buf ) ) ? sizeof( buf ) : (uint16_t)( size - got );
    int16_t n = Client->recv( buf, want );
    if ( n < 0 ) { failed = 1; break; }
    if ( n > 0 ) {
      if ( write( fd, buf, n ) != n ) { failed = 2; break; }
      for ( int16_t i = 0; i < n; i++ ) sum += buf[i];
      got += n;
      lastData = TIMER_GET_CURRENT( );
      if ( Timer_diff( lastShow, lastData ) > 9 ) {
        char st[40];
        sprintf( st, "Receiving %lu/%lu", got, size );
        setStatus( st );
        drawFrame( );
        lastShow = lastData;
      }
      continue;
    }
    if ( Client->isRemoteClosed( ) || Client->isClosed( ) ) { failed = 1; break; }
    if ( Timer_diff( lastData, TIMER_GET_CURRENT( ) ) > TIMER_MS_TO_TICKS( 30000ul ) ) { failed = 3; break; }
    if ( checkKeys( ) ) { failed = 4; break; }
  }
  close( fd );
  setStatus( ClientDesc );
  drawFrame( );

  if ( failed || got != size ) {
    unlink( tmp );
    const char *why = failed == 2 ? "disk write failed (disk full?)" :
                      failed == 3 ? "timed out" :
                      failed == 4 ? "cancelled at the console" : "connection lost";
    paneMsg( ATTR_ERR, "Upload failed: %s after %lu bytes", why, got );
    sendLine( "RSHELL: upload failed: %s after %lu of %lu bytes", why, got, size );
    return;
  }

  unlink( name );
  if ( rename( tmp, name ) != 0 ) {
    sendLine( "RSHELL: received, but could not rename %s to %s", tmp, name );
    return;
  }
  sendLine( "OK %lu bytes sum %04X", got, sum );
}


// *kbd: how keys reach programs, with counters from the last command.
// *kbd test: push Shift+A through the INT 9 chain as scancodes and see what
// the BIOS makes of it, then time the single-stepping.
static void cmdKbd( uint8_t test ) {
  sendLine( "keys: %s; INT 9 is %Fp, BIOS %s, shift flags %02X",
            ScanMode == 0 ? "BIOS buffer only (-noscan)" :
            ScanMode == 2 ? "always as scancodes (-scan)" : "as scancodes if the program hooks INT 9",
            (void far *)_dos_getvect( 0x09 ),
            ( *(uint8_t far *)MK_FP( 0x40, 0x96 ) & 0x10 ) ? "enhanced" : "83/84-key", BDA_SHIFT );
  sendLine( "last command: %u bytes from the client, %u scancodes (%u instructions stepped for the last one)",
            DiagKeys, DiagSims, DiagSimSteps );
  sendLine( "              hooks ran %u times (INT 16h), %u (INT 28h), %u (timer); %u screen scans",
            DiagKbdCalls, DiagIdleCalls, DiagTickCalls, DiagScans );

  if ( !test ) return;

  BDA_KBHEAD = BDA_KBTAIL;
  KbdSim( 0x36 ); KbdSim( 0x1E ); KbdSim( 0x9E ); KbdSim( 0xB6 );
  uint16_t steps = SimSteps;
  uint16_t key = biosIsKeyReady( ) ? biosKeyRead( ) : 0;
  uint16_t want = ( BDA_SHIFT & 0x40 ) ? 0x1E61 : 0x1E41;
  sendLine( "test: Shift+A gave key %04X (%s), %u instructions stepped per scancode",
            key, key == want ? "correct" : "WRONG", steps );
  uint32_t t = ticksNow( );
  for ( uint8_t i = 0; i < 50; i++ ) { KbdSim( 0x36 ); KbdSim( 0xB6 ); }
  sendLine( "test: 100 simulated keyboard interrupts took %lu ticks (18.2/s)", ticksNow( ) - t );
  BDA_SHIFT &= 0xF0;
}


// *snap: the DOS screen as it is, for a screenshot on the client. Runs
// before the command line is shown in the pane, so the screen still looks
// the way it did at the prompt. Sends "SNAP <cols> <rows>", then one line
// per row: each cell as 4 hex digits, character then attribute. Nothing is
// written to the pane while it sends.
static void cmdSnap( void ) {
  static const char hex[] = "0123456789ABCDEF";
  static char line[MAX_COLS * 4 + 3];
  char head[24];
  sprintf( head, "SNAP %u %u\r\n", ScrCols, ScrRows );
  if ( sendStr( head ) ) return;
  for ( uint16_t r = 0; r < ScrRows; r++ ) {
    uint16_t far *v = Video + r * ScrCols;
    char *o = line;
    for ( uint16_t c = 0; c < ScrCols; c++ ) {
      uint16_t cell = v[c];
      *o++ = hex[( cell >> 4 ) & 15];  *o++ = hex[cell & 15];          // character
      *o++ = hex[( cell >> 12 ) & 15]; *o++ = hex[( cell >> 8 ) & 15]; // attribute
    }
    *o++ = '\r'; *o++ = '\n';
    if ( sendAll( line, o - line ) ) return;
  }
}


static uint8_t isWord( const char *s, const char *word ) {
  return stricmp( s, word ) == 0;
}


// Returns 1 if the session should end.
static uint8_t handleLine( void ) {

  CmdLine[CmdLen] = 0;

  // Trim
  char *cmd = CmdLine;
  while ( *cmd == ' ' || *cmd == '\t' ) cmd++;
  char *end = cmd + strlen( cmd );
  while ( end > cmd && (end[-1] == ' ' || end[-1] == '\t') ) *--end = 0;

  uint8_t overflow = CmdOverflow;
  CmdLen = 0; CmdOverflow = 0;

  if ( !overflow && isWord( cmd, "*snap" ) ) {
    cmdSnap( );
    sendPrompt( 0 );
    return 0;
  }

  panePuts( cmd, ATTR_CMD );
  panePutc( '\n' );
  drawPane( );

  if ( overflow ) {
    paneMsg( ATTR_ERR, "Command too long (max %u chars)", CMD_MAX );
    sendStr( "RSHELL: command too long\r\n" );
  }
  else if ( isWord( cmd, "exit" ) || isWord( cmd, "logout" ) ) {
    sendStr( "Bye.\r\n" );
    return 1;
  }
  else if ( isWord( cmd, "*mcb" ) ) {
    cmdMcb( );
  }
  else if ( isWord( cmd, "*stats" ) ) {
    cmdStats( );
  }
  else if ( isWord( cmd, "*info" ) ) {
    cmdInfo( );
  }
  else if ( isWord( cmd, "*heap" ) ) {
    cmdHeap( );
  }
  else if ( isWord( cmd, "cls" ) ) {
    // COMMAND's CLS clears through the BIOS, which would look like a
    // full-screen program. Clear the pane and the client's screen instead.
    for ( uint16_t i = 0; i < (uint16_t)PaneH * PaneW; i++ ) Shadow[i] = (ATTR_TEXT << 8) | ' ';
    CurCol = 0;
    drawPane( );
    sendStr( "\x1b[H\x1b[2J" );
    if ( QuitRequested ) return 1;
    sendPrompt( 1 );
    return 0;
  }
  else if ( isWord( cmd, "*kbd" ) || isWord( cmd, "*kbd test" ) ) {
    cmdKbd( cmd[4] != 0 );
  }
  else if ( isWord( cmd, "*restart" ) || strnicmp( cmd, "*restart ", 9 ) == 0 ) {
    // "*restart -debug" (or "*restart -" for none) changes the options.
    if ( cmd[8] ) {
      char *args = cmd + 9;
      while ( *args == ' ' ) args++;
      if ( *args == '-' && args[1] == 0 ) args++;
      RestartCmd[0] = 0;
      if ( strlen( RestartName ) + 1 + strlen( args ) < sizeof( RestartCmd ) ) {
        strcpy( RestartCmd, RestartName );
        if ( *args ) { strcat( RestartCmd, " " ); strcat( RestartCmd, args ); }
      }
    }
    if ( RestartCmd[0] == 0 ) {
      sendLine( "RSHELL: cannot restart: the command for %s does not fit in the keyboard buffer (15 keys)", ProgPath );
    }
    else {
      sendLine( "Restarting: %s", RestartCmd );
      RestartRequested = 1;
      QuitRequested = 1;
      return 1;
    }
  }
  else if ( isWord( cmd, "*bench" ) ) {
    cmdBench( );
  }
  else if ( strnicmp( cmd, "*recv ", 6 ) == 0 ) {
    cmdRecv( cmd + 6 );
  }
  else if ( isWord( cmd, "*screen" ) || strnicmp( cmd, "*screen ", 8 ) == 0 ) {
    char *sc = cmd + 7;
    while ( *sc == ' ' ) sc++;
    runCommandScreen( sc );
    if ( Client == NULL || Client->isClosed( ) ) return 1;
  }
  else if ( *cmd ) {
    if ( FileMode ) runCommandFile( cmd ); else runCommandLive( cmd );
    if ( Client == NULL || Client->isClosed( ) ) return 1;
  }

  if ( QuitRequested ) return 1;
  sendPrompt( 0 );
  return 0;
}


static void serveClient( void ) {

  sprintf( ClientDesc, "Connected: %d.%d.%d.%d:%u",
           Client->dstHost[0], Client->dstHost[1],
           Client->dstHost[2], Client->dstHost[3], Client->dstPort );
  setStatus( ClientDesc );
  paneMsg( ATTR_INFO, "*** %s", ClientDesc );
  tameRtt( );

  {
    char banner[100];
    union REGS r;
    r.h.ah = 0x30;
    int86( 0x21, &r, &r );
    sprintf( banner, "RSHELL %s on DOS %u.%02u - type EXIT to disconnect\r\n\r\n",
             RSHELL_VERSION, r.h.al, r.h.ah );
    sendStr( banner );
  }
  sendPrompt( 1 );

  CmdLen = 0; CmdOverflow = 0;
  TnState = TN_DATA; LastWasCR = 0;
  uint8_t done = 0;

  while ( !done ) {

    Utils::processPackets( );
    tameRtt( );

    // One byte at a time: anything after a command line stays queued on the
    // socket so the command it starts can read it as keystrokes.
    uint8_t ch;
    int16_t n;
    while ( !done && (n = Client->recv( &ch, 1 )) == 1 ) {
      int16_t c = inputByte( ch );
      if ( c < 0 ) continue;
      if ( c == '\r' ) {
        done = handleLine( );
        break;
      }
      else if ( c == 0x08 ) {
        if ( CmdLen ) CmdLen--;
      }
      else if ( c == 0x03 ) {               // Ctrl-C: drop the line, like DOS
        CmdLen = 0; CmdOverflow = 0;
        sendStr( "^C" );
        sendPrompt( 0 );
      }
      else if ( c >= 0x20 ) {
        if ( CmdLen < CMD_MAX ) CmdLine[CmdLen++] = (char)c;
        else CmdOverflow = 1;
      }
      // Other control characters are ignored.
    }
    if ( n < 0 ) break;

    if ( !Client->recvDataWaiting( ) && (Client->isRemoteClosed( ) || Client->isClosed( )) ) break;

    uint8_t k = checkKeys( );
    if ( k == 1 ) break;
    if ( k == 2 ) {
      paneMsg( ATTR_INFO, "*** Dropping client (F2)" );
      sendStr( "\r\nRSHELL: disconnected by the DOS console.\r\n" );
      break;
    }
  }

  paneMsg( ATTR_INFO, "*** Disconnected" );
  Client->close( );
  TcpSocketMgr::freeSocket( Client );
  Client = NULL;
}


// ---------------------------------------------------------------------------

static void usage( void ) {
  fprintf( stderr,
    "RSHELL %s - remote DOS command shell over mTCP\n\n"
    "Usage: rshell [-port <n>] [-debug] [options]\n\n"
    "  -port <n>     TCP port to listen on (default 2000)\n"
    "  -file         capture stdout to a temp file instead of live console capture\n"
    "  -tmp <file>   temp file for -file, full path (default %%TEMP%%\\RSHELL.$$$ or C:\\RSHELL.$$$)\n"
    "  -debug        show hook progress markers in the top-right corner\n"
    "  -noauto       don't switch to screen mode when a program draws on the screen\n"
    "  -noscan       keys only through the BIOS buffer, never as keyboard interrupts\n"
    "  -scan         keys always as keyboard interrupts (default: only for programs\n"
    "                with their own INT 9 handler)\n"
    "  -no28 -no29 -notick   debugging: skip the INT 28h (input), INT 29h (output)\n"
    "                or INT 08h (timer) hook\n"
    "\nBuilt-ins: *screen [cmd] mirrors the screen (full-screen programs; no cmd =\n"
    "  interactive COMMAND.COM), *recv, *restart, *kbd [test], *stats, *mcb, *info,\n"
    "  *heap, *bench, *snap. Telnet ABORT ends the running program.\n\n"
    "Connect with: nc <dos-ip> 2000      F2 drops the client, F10 quits.\n"
    "WARNING: no authentication. Anyone who can reach the port can run commands.\n",
    RSHELL_VERSION );
  exit( 1 );
}


static void parseArgs( int argc, char *argv[] ) {
  TmpFile[0] = 0;
  for ( int i = 1; i < argc; i++ ) {
    if ( stricmp( argv[i], "-port" ) == 0 && i + 1 < argc ) {
      ListenPort = atoi( argv[++i] );
      if ( ListenPort == 0 ) usage( );
    }
    else if ( stricmp( argv[i], "-debug" ) == 0 ) {
      DebugMarks = 1;
    }
    else if ( stricmp( argv[i], "-no28" ) == 0 ) {
      Hook28 = 0;
    }
    else if ( stricmp( argv[i], "-no29" ) == 0 ) {
      Hook29 = 0;
    }
    else if ( stricmp( argv[i], "-notick" ) == 0 ) {
      HookTick = 0;
    }
    else if ( stricmp( argv[i], "-scan" ) == 0 ) {
      ScanMode = 2;
    }
    else if ( stricmp( argv[i], "-noscan" ) == 0 ) {
      ScanMode = 0;
    }
    else if ( stricmp( argv[i], "-noauto" ) == 0 ) {
      AutoScreen = 0;
    }
    else if ( stricmp( argv[i], "-file" ) == 0 ) {
      FileMode = 1;
    }
    else if ( stricmp( argv[i], "-tmp" ) == 0 && i + 1 < argc ) {
      strncpy( TmpFile, argv[++i], sizeof( TmpFile ) - 1 );
    }
    else {
      usage( );
    }
  }

  if ( TmpFile[0] == 0 ) {
    char *t = getenv( "TEMP" );
    if ( t == NULL ) t = getenv( "TMP" );
    if ( t != NULL && strlen( t ) < 60 ) {
      strcpy( TmpFile, t );
      uint8_t l = strlen( TmpFile );
      if ( l && TmpFile[l-1] != '\\' ) strcat( TmpFile, "\\" );
      strcat( TmpFile, "RSHELL.$$$" );
    }
    else {
      strcpy( TmpFile, "C:\\RSHELL.$$$" );
    }
  }
}


// *restart quits and leaves the command that starts us again in the BIOS
// keyboard buffer for COMMAND.COM to read, as if typed. That is 15 keys at
// most, so the directory is left out when it is the one we go back to.
static void buildRestart( int argc, char *argv[] ) {
  strncpy( ProgPath, argv[0], sizeof( ProgPath ) - 1 );
  char *dot = strrchr( ProgPath, '.' );
  if ( dot ) *dot = 0;
  char cmd[100];
  char *slash = strrchr( ProgPath, '\\' );
  if ( slash && (uint16_t)( slash - ProgPath ) == strlen( StartDir ) - ( StartDir[3] == 0 ) &&
       strnicmp( ProgPath, StartDir, slash - ProgPath ) == 0 )
    strcpy( cmd, slash + 1 );
  else
    strcpy( cmd, ProgPath );
  strcpy( RestartName, cmd );
  for ( int i = 1; i < argc && strlen( cmd ) < 40; i++ ) { strcat( cmd, " " ); strcat( cmd, argv[i] ); }
  if ( strlen( cmd ) < sizeof( RestartCmd ) ) strcpy( RestartCmd, cmd );
}


int main( int argc, char *argv[] ) {

  // Watcom's startup grows DGROUP to a full 64K for a near heap that the
  // compact model never uses. Hand that back to DOS first, so the far heap
  // (mTCP buffers, screen shadow) is placed right after us and the child
  // gets ~40K more.
  _nheapshrink( );

  parseArgs( argc, argv );

  unsigned drv;
  _dos_getdrive( &drv );
  StartDrive = drv;
  getcwd( StartDir, sizeof( StartDir ) );
  buildRestart( argc, argv );

  if ( Utils::parseEnv( ) != 0 ) exit( 1 );

  // Each TCP send buffer is sized from the MTU. We never send more than a
  // 512 byte batch, so a small MTU keeps the buffers small.
  if ( MyMTU > SMALL_MTU ) MyMTU = SMALL_MTU;

  if ( Utils::initStack( 2, XMIT_BUFS, ctrlBreakHandler, ctrlCHandler ) ) {
    fprintf( stderr, "Failed to initialize TCP/IP - exiting\n" );
    exit( 1 );
  }

  screenInit( );
  biosSetCursorShape( 0x2000 );

  // Screen mode's copy of the screen, allocated now: it may be needed from
  // inside a hook, where asking DOS for memory is not allowed.
  SentRows = ScrRows;
  SentCols = ScrCols;
  Sent = (uint16_t far *)_fmalloc( (uint16_t)SentRows * SentCols * 2 );

  // For ending a program from the client: room for a copy of the interrupt
  // vectors, and DOS's critical error flag (the byte before InDOS).
  {
    union REGS r;
    struct SREGS sr;
    r.h.ah = 0x34;
    intdosx( &r, &r, &sr );
    DosErrorMode = (uint8_t far *)MK_FP( sr.es, r.x.bx - 1 );
    IvtSave = (uint32_t far *)_fmalloc( 1024 );
    FirstMcb = firstMcb( );
  }
  setTitle( );
  setStatus( "Starting" );
  repaint( );
  if ( DebugMarks ) watchInstall( );

  paneMsg( ATTR_INFO, "RSHELL %s - my IP is %d.%d.%d.%d, %s capture",
           RSHELL_VERSION, MyIpAddr[0], MyIpAddr[1], MyIpAddr[2], MyIpAddr[3],
           FileMode ? "file" : "live" );
  paneMsg( ATTR_ERR, "No authentication: anyone on the network can run commands here." );

  while ( !QuitRequested ) {

    char st[40];
    sprintf( st, "Listening on port %u", ListenPort );
    setStatus( st );
    setTitle( );
    drawFrame( );
    paneMsg( ATTR_INFO, "*** %s", st );

    TcpSocket *listener = TcpSocketMgr::getSocket( );
    if ( listener == NULL || listener->listen( ListenPort, RCV_BUF_SIZE ) ) {
      paneMsg( ATTR_ERR, "Could not listen on port %u", ListenPort );
      break;
    }

    while ( !QuitRequested ) {
      Utils::processPackets( );
      Client = TcpSocketMgr::accept( );
      if ( Client != NULL ) break;
      checkKeys( );
    }

    listener->close( );
    TcpSocketMgr::freeSocket( listener );

    if ( Client != NULL ) {
      if ( QuitRequested ) {
        Client->close( );
        TcpSocketMgr::freeSocket( Client );
        Client = NULL;
        break;
      }
      serveClient( );
    }
  }

  watchRemove( );
  screenRestore( );

  // Put the user back where they started.
  unsigned total;
  _dos_setdrive( StartDrive, &total );
  chdir( StartDir );

  if ( RestartRequested ) {
    BDA_KBHEAD = BDA_KBTAIL;
    for ( char *c = RestartCmd; *c; c++ ) bufferKey( asciiToKey( *c ) );
    bufferKey( 0x1C0D );
  }

  shutdown( 0 );
  return 0;
}
