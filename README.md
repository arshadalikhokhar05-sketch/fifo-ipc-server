# FIFO IPC Server

[![CI](https://github.com/arshadalikhokhar05-sketch/fifo-ipc-server/actions/workflows/ci.yml/badge.svg)](https://github.com/arshadalikhokhar05-sketch/fifo-ipc-server/actions/workflows/ci.yml)
![Language](https://img.shields.io/badge/language-C11-blue)
![Platform](https://img.shields.io/badge/platform-Linux-lightgrey)
![License](https://img.shields.io/badge/license-MIT-green)

A multi-client **client–server application in C** that uses **named pipes (FIFOs)** for
inter-process communication on Linux. Built as an Operating Systems semester project and
hardened into a small, well-tested IPC reference implementation.

One well-known FIFO receives requests from every client; each client owns a private FIFO
on which the server sends back its reply, so answers can never be mixed up between clients.

## Features

| Area | What you get |
|------|--------------|
| **IPC** | `mkfifo`, `open`, `read`, `write`, `close`, `unlink`, `poll`, `sigaction`, `fcntl` locking |
| **Commands** | `TIME`, `ECHO msg`, `ADD a b`, `CALC expr`, `WHO`, `STATS`, `HELP`, `EXIT` |
| **Multi-client** | Any number of simultaneous clients (up to 128 registered), correct reply routing |
| **Reliability** | Reply timeouts, stale-reply rejection (sequence numbers), crashed-client detection and cleanup, no hangs on missing server |
| **Safety** | Single-instance lock, validated response paths, symlink/non-FIFO refusal, log-injection protection, graceful shutdown |
| **Observability** | Timestamped activity log (stdout and optional `-l file`), live `STATS` and `WHO` |
| **Quality** | 56-check integration test suite, builds warning-free with `-Wall -Wextra -Wpedantic -Wconversion`, also tested under AddressSanitizer/UBSan, GitHub Actions CI |

## Demo

![Server and three clients (C101, C102, C103) running in separate terminals, with the 56-check test suite passing](docs/images/final-output.png)

*One server and three clients in separate terminals on Parrot OS. Each client gets only its own replies, and `make test` reports 56 passed, 0 failed.*

## Quick start

Requirements: Linux, `gcc` (or `clang`), `make`.

```sh
git clone https://github.com/arshadalikhokhar05-sketch/fifo-ipc-server.git
cd fifo-ipc-server
make                 # builds build/server and build/client
```

**Terminal 1 – server**

```sh
./build/server
```

**Terminals 2, 3, 4 – clients** (each with its own ID)

```sh
./build/client C101
./build/client C102
./build/client C103
```

Type commands at the `>` prompt:

```text
Connected as C101. Type HELP for commands, EXIT to quit.
> TIME
Server: Server time: 2026-11-04 12:08:18
> ECHO Hello
Server: Hello
> ADD 10 20
Server: 30
> CALC (2 + 3) * 4 ^ 2
Server: 80
> FOO
Server: Error: unknown command. Type HELP to see available commands.
> EXIT
Client session ended.
```

`EXIT` closes only that client. Stop the server with `Ctrl+C` (or `kill -TERM <pid>`): it
removes its FIFO and lock file.

### Commands

| Command | Description | Example |
|---------|-------------|---------|
| `TIME` | Current server time | `TIME` |
| `ECHO message` | Returns the message | `ECHO Hello` |
| `ADD a b` | Sum of two integers (overflow-checked) | `ADD 10 20` → `30` |
| `CALC expression` | `+ - * / % ^`, parentheses, unary minus | `CALC -2^2` → `-4` |
| `WHO` | Lists connected clients | `WHO` |
| `STATS` | Uptime, active/peak clients, processed, errors, rejected | `STATS` |
| `HELP` | Lists commands | `HELP` |
| `EXIT` / `QUIT` | Ends the client session (handled by the client) | `EXIT` |

Command names are case-insensitive.

### Server options

```text
./build/server [-f fifo_path] [-l logfile] [-h] [-V]
  -f fifo_path  well-known request FIFO (default /tmp/os_server_fifo)
  -l logfile    also append the activity log to this file
```

### Client options and scripting

```text
./build/client [-f server_fifo] [-t seconds] [-c command] [client-id]
```

The client is scriptable: with `-c` or piped input it prints only the reply and uses exit codes.

```sh
./build/client -c "ADD 10 20" demo           # prints: 30
printf 'TIME\nHELP\n' | ./build/client demo  # several commands in one session
```

| Exit code | Meaning |
|-----------|---------|
| 0 | success |
| 1 | error reply (e.g. invalid command) or bad usage |
| 2 | server unreachable |
| 3 | timed out waiting for a reply |

## How it works

```mermaid
sequenceDiagram
    participant C as Client C101
    participant S as Server
    Note over C: mkfifo /tmp/os_C101_<pid>_fifo
    C->>S: CONNECT (via /tmp/os_server_fifo)
    S-->>C: Welcome (via private FIFO)
    C->>S: COMMAND "ADD 10 20", seq=2
    Note over S: validate path, execute, log
    S-->>C: Response "30", seq=2
    C->>S: DISCONNECT
    Note over C: unlink private FIFO
```

```text
CLIENT 1 ── request ──► ┐
CLIENT 2 ── request ──► ├─► /tmp/os_server_fifo ──► SERVER (poll loop)
CLIENT 3 ── request ──► ┘
CLIENT 1 ◄── reply ──── /tmp/os_C101_<pid>_fifo ◄── SERVER
CLIENT 2 ◄── reply ──── /tmp/os_C102_<pid>_fifo ◄── SERVER
CLIENT 3 ◄── reply ──── /tmp/os_C103_<pid>_fifo ◄── SERVER
```

Key design points (full detail in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)):

- **Fixed-size records** smaller than `PIPE_BUF` → each `write()` is atomic, so concurrent
  clients never interleave bytes in the shared FIFO.
- **Server opens its FIFO `O_RDWR | O_NONBLOCK` and waits in `poll()`** → no EOF busy-loop when
  no client is connected, and signals are handled promptly.
- **Sequence numbers** in every request/response → a late reply to a timed-out request is
  discarded instead of being shown as the answer to the next command.
- **Untrusted response paths** are validated (`/tmp/os_<id>_<pid>_fifo`, must be a FIFO owned
  by the server's user, no symlinks) before the server writes anything.

## Testing

```sh
make test      # 56 integration checks against a real server and real clients
make debug     # rebuild with AddressSanitizer + UBSan
make test      # run the same suite under the sanitizers
```

The suite covers basic commands, `CALC`, error handling, three concurrent clients with reply
routing, clean client exit, crashed-client recovery, hostile requests, graceful shutdown and
the "no server" case. See [docs/TESTING.md](docs/TESTING.md) for the test-to-requirement matrix.

## Repository layout

```text
.
├── include/protocol.h      wire format shared by client and server
├── src/server.c            server: event loop, commands, registry, safety checks
├── src/client.c            client: private FIFO, interactive/scriptable modes
├── tests/run_tests.sh      integration test suite
├── tests/send_raw.c        helper that sends hand-crafted (hostile) requests
├── docs/                   architecture, testing, project report, presentation guide
│   └── images/             screenshots used in this README
├── .github/workflows/      CI (build + tests, GCC and Clang, sanitizers)
├── Makefile
└── LICENSE
```

## Limitations

- Linux only (relies on POSIX FIFOs, `PIPE_BUF` atomicity and `/tmp`).
- Local machine only: FIFOs are not network sockets.
- No authentication: client identity is a label and a PID, so this is a teaching project, not
  a security boundary. Server and clients are expected to run as the same user.
- The server is single-process and handles requests one at a time, which is ideal for short
  requests; long-running commands would need `fork()` or threads (see the design notes).

## Documentation

- [Architecture and protocol](docs/ARCHITECTURE.md)
- [Testing](docs/TESTING.md)
- [Project report](docs/PROJECT_REPORT.md)
- [Presentation and demo guide](docs/PRESENTATION.md)

## License

MIT, see [LICENSE](LICENSE).
