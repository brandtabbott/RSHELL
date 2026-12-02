RSHELL
======

![RSHELL](screenshots/rshell.png)

Have you ever been tinkering away on one of your vintage DOS machines and
thought to yourself, "It would be cool to hook an AI up to this"? Well, now
you can (to the chagrin of many, I'm sure).

I enjoy playing with old machines, but my knowledge doesn't go very deep when
it comes to device drivers and snooping through memory to find issues.  This is
where an AI can really help out.

I won't lie and say "I wrote this," because I didn't. Claude wrote it and I
just nudged it along.  If you get some use out of it, cool.  I decided to
publish it because Claude was able to use RSHELL to find a bug in an open
source network card driver, which [you can read about here](https://github.com/brandtabbott/3C509B-nestor).

Just give me the executable
---------------------------

Download [RSHELL.EXE](https://github.com/brandtabbott/RSHELL/releases/latest/download/RSHELL.EXE)
from the [latest release](https://github.com/brandtabbott/RSHELL/releases/latest). Then see [Usage](#usage).

What it does
------------

RSHELL is a remote command shell for DOS. It runs on the DOS machine and
listens on a TCP port.  It runs each line you send through `COMMAND.COM` and
streams the output back as it is produced.  Obviously, you would only run this on something you're cool with exposing to your entire LAN.

Requirements
------------

- A packet driver for your network card, and a working [mTCP](https://www.brutman.com/mTCP/)
  configuration.

Building
--------

RSHELL is cross-compiled on Linux with [Open Watcom 1.9](https://github.com/open-watcom/open-watcom-1.9).

    $ git clone --recursive https://github.com/brandtabbott/RSHELL.git
    $ cd rshell
    $ WATCOM=/path/to/watcom ./build.sh

The result is `build/rshell.exe`.

Usage
-----

On the DOS machine:

    C:\> RSHELL [-port <n>] [-debug] [options]

| Option | Meaning |
|--------|---------|
| `-port <n>` | TCP port to listen on (default 2000) |
| `-debug` | Show hook activity and the child's live CS:IP in the top-right corner |
| `-file` | Capture stdout through a temp file instead of live capture |
| `-tmp <file>` | Temp file for `-file` (default `%TEMP%\RSHELL.$$$` or `C:\RSHELL.$$$`) |
| `-noauto` | Don't switch to screen mode when a program draws on the screen |
| `-scan` / `-noscan` | Always / never send keys as simulated keyboard interrupts |
| `-no28` `-no29` `-notick` | Troubleshooting: skip the INT 28h, INT 29h or INT 08h hook |

From another machine, use any raw TCP client (`nc 192.168.1.50 2000`) telnet also works.

If you want an AI agent to drive the machine, point it at [AGENTS.md](AGENTS.md).

Secret client commands
----------------------

These are commands Claude built in that can be used during an RSHELL session:

| Command | What it does |
|---------|--------------|
| `*mcb` | Walks the DOS memory control block chain: segment, owner, size and name of every block, with RSHELL's own blocks marked and broken MCBs flagged |
| `*info` | Shows which MCB holds RSHELL's PSP, data segment, client socket and a far heap probe, and warns if one isn't RSHELL's |
| `*heap` | Lists RSHELL's far heap blocks (to find what is holding memory) |
| `*stats` | Packet, TCP and socket counters: sent/received, retransmits, checksum errors, round-trip time |
| `*kbd` | How keys reached the last program (BIOS buffer or simulated interrupts), with counters |
| `*kbd test` | Pushes Shift+A through the INT 9 chain as scancodes and checks that it arrives as `1E41` |
| `*snap` | Sends the DOS machine's own screen (every character and colour) as hex, one line per row, so a client can make a screenshot. It's taken before `*snap` itself is shown, so the screen looks just as it did at the prompt |
| `*bench` | Times each stage of the console output path, in BIOS ticks |
| `*screen [cmd]` | Runs `cmd` in screen mode, mirroring the whole screen. With no command it opens an interactive `COMMAND.COM` (type `EXIT` to return) |
| `*recv <file> <size>` | Receives a file over the session (used by `client/rsh-put`). It is written to a temp file first and replaces the target only once it is complete |
| `*restart [options]` | Exits and types its own command line back into the keyboard buffer, so DOS starts the (possibly new) RSHELL.EXE again. `*restart -debug` changes the options; `*restart -` clears them |
| `cls` | Clears both the DOS screen pane and the client's terminal |
| `exit` / `logout` | Disconnects. RSHELL keeps listening |

If you connect with `telnet`, press **Ctrl+]** to get the `telnet>` prompt, then type:

- `send abort` to end the running program, even if it has hung.
- `send ayt` to redraw the screen of a full-screen program.

Disconnecting also ends a running program.

License
-------

Copyright (c) 2026 Brandt Abbott. RSHELL's own source is distributed under the
MIT License; see [LICENSE](LICENSE).