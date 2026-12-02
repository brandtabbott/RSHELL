# AGENTS.md

How an AI coding agent should work with RSHELL: building it, changing it, and
using it to drive a real DOS machine.

## Building

    git submodule update --init
    ./build.sh                 # needs Open Watcom 1.9; set WATCOM if it isn't in ~/opt/watcom

The output is `build/rshell.exe`, a 16-bit real-mode DOS program (8086, compact
memory model). The version is `RSHELL_VERSION` in `src/RSHELL.CPP`. The mTCP
submodule is upstream code: don't edit it.

## How the code fits together

`src/RSHELL.CPP` is everything in C++, and `src/HOOKS.ASM` holds the interrupt
entry points and anything that has to be assembly.

- **Main loop:** `main` listens for a client and `serveClient` reads its lines.
  `handleLine` runs `*` commands itself and hands everything else to
  `COMMAND.COM /C` (`runCommandLive`, through `DosExec`).
- **While a command runs** RSHELL has no main loop of its own. It works only from
  interrupt hooks the child program triggers:
  - INT 29h: console output. `Int29Tramp` has an assembly fast path, and
    everything else goes to `hookOut`. Output is batched into TCP segments.
  - INT 28h: DOS is idle, waiting for input (`hookIdle`).
  - INT 16h: the program is asking for a key (`hookKbd`).
  - INT 08h: the timer, for programs that call none of the above (`hookTick`).

  Each hook polls the network (`pollInput`), feeds keys to the program, and
  checks for Abort or a lost client (`checkClientGone`, then `killChild`).
- **Keys** go into the BIOS keyboard buffer. If the program has its own INT 9
  handler (EDIT and QBasic do), `KbdSim` delivers them as scancodes instead: it
  single-steps the whole INT 9 chain with the trap flag and answers its
  `IN AL,60h` itself.
- **Screen mode:** when a program draws on the screen directly, `autoCheck`
  notices and switches to screen mode. `scanScreen` then diffs video memory
  against the last copy sent and sends only the changes, as ANSI and UTF-8.
- **Abort** (`killChild` and `KillRun`): restores the interrupt vectors saved
  before the command, then ends every program loaded since the command
  started, newest first.

Things that bite when changing it:

- **DS is scratch in the compact model.** Watcom treats DS as a scratch
  register and reaches DGROUP through SS. Assembly that calls C must reload DS
  before touching its own variables.
- **Index arrays with `uint16_t`.** Watcom 1.9 has used a stale BH when
  indexing with a `uint8_t`. Check the generated code with `wdis` when in doubt.
- **Hook code must not call DOS (INT 21h).** That rules out `malloc`, file I/O,
  the C library's `time()` (RSHELL replaces it with a BIOS-tick version) and
  console `printf`. Allocate up front in `main`.
- **8086 trap flag quirk:** no trap happens after an instruction that loads a
  segment register, so `KbdSim` has to look ahead past one. The trap-flag code
  must keep working on an 8086.
- **Keyboards differ.** On an 83/84-key keyboard, cursor keys are number-pad
  scancodes. Remote Shift uses the right Shift scancode, because some TSRs
  watch Left Shift for their hotkeys.
- **No emulator rig.** Changes are tested on real hardware.

## Talking to the DOS machine

Ask the user for the machine's address, then:

    export RSH_HOST=<ip-of-dos-machine> RSH_PORT=2000

The clients are Python 3 scripts with no dependencies, except `rsh-screen`,
which needs `pip install pyte`.

| Tool | Use it for |
|------|------------|
| `client/rsh 'cmd1' 'cmd2' ...` | Run commands and print their output. This is the main tool. |
| `client/rsh -t 120 'cmd'` | Use a longer timeout. A command still running at the timeout is ended. |
| `client/rsh -k 'debug' 'd 40:0\rq\r'` | Run a program, then type keys into it. Always end with the keys that quit it. |
| `client/rsh-put local 'C:\PATH\FILE'` | Upload a file. The target is replaced only once the whole file has arrived. |
| `client/rsh-screen 'edit' 'wait 2' 'keys \x1bf' ...` | Drive a full-screen program and print the rendered screen. |
| `client/rsh-test.py HOST PORT ...` | Print output with timestamps, to debug streaming. |

The built-in `*` commands (`*mcb`, `*info`, `*stats`, `*heap`, `*kbd`,
`*snap`, ...) are listed in the README. Run them through `rsh` like any other
command.

### Writing your own client

- Send a command line ending in CR, then read until a `C:\...>` prompt.
- RSHELL doesn't echo command lines, but programs like DEBUG echo their own
  input.
- Keep your sending side open until you have read everything. mTCP sends
  nothing once the client has closed its side, so `nc -N`-style clients get no
  output.
- Closing the connection ends any running program, once the keys already sent
  have been used.
- Telnet Abort is the bytes `FF EE`. Are You There (a full redraw in screen
  mode) is `FF F6`.

### Screenshots

`*snap` replies with `SNAP <cols> <rows>`, then one line per row. Each cell is
four hex digits: the character, then the attribute (VGA colours, foreground in
the low nibble). It shows the screen as it was at the prompt. To turn it into
an image, draw each character from code page 437 with a VGA 8×16 font, such as
Linux's `Uni2-VGA16.psf.gz`, in 9-pixel-wide cells.

### Rules

- **It is a real computer.** It may hold someone's only copy of their files.
  Don't run `FORMAT`, `FDISK`, `DEL /S`-style commands or write to disk
  sectors without the user's explicit OK.
- **One client at a time.** If the user is connected, your connection is
  refused. Ask; don't retry in a loop.
- **The link may be slow and lossy.** Occasional "no prompt from RSHELL" or
  connection failures are normal on vintage NICs. Retry once. Don't chain a
  deploy step onto an `rsh` call whose exit code you haven't checked (a
  `| tail` hides it).
- **Never leave a program running.** If a command hangs, `rsh` sends Abort at
  the timeout. Check that the prompt came back.
- **Look at memory freely, but don't change it.** DEBUG's `d` (dump) and `u`
  (unassemble) are safe. `e`, `f`, `m` and `a` may only write inside DEBUG's
  own segment (`ds:` addresses). `w`, `l` and `o` touch the disk and hardware
  ports: ask first.

### Updating RSHELL itself

1. Find where it lives: look in `AUTOEXEC.BAT`, or run `dir \rshell.exe /s`.
2. Keep the running build as a fallback, because a broken build can only be
   fixed at the machine's own keyboard:
   `client/rsh 'copy C:\DIR\RSHELL.EXE C:\DIR\RSHELLOLD.EXE'`
3. Upload and restart:
   `client/rsh-put build/rshell.exe 'C:\DIR\RSHELL.EXE' && client/rsh '*restart'`
   `*restart` exits and types its own command line back into the BIOS keyboard
   buffer. It is listening again within about 15 seconds; poll the port.
4. Check it: run the command you changed, try an Abort, and drop the connection
   while a program waits for input. RSHELL should be listening again at once.
   Then make sure `*mcb` shows no leftover programs.
