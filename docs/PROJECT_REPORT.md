# Client–Server Communication Using Named Pipes (FIFOs)

**Course:** Operating Systems  **Project type:** Semester project  **Platform:** Linux (developed on Parrot OS)
**Language:** C11  **Author:** type your real name here

---

## 1. Problem statement

A university department needs a simple service in which several students can send requests to a
central server at the same time. The server must process each request and return the answer to
the student who asked, without ever mixing up replies between students.

The task is to build this on Linux in C using **named pipes (FIFOs)** and to demonstrate the
operating-system concepts behind it: inter-process communication (IPC), system calls, blocking
behaviour, synchronisation, signals and process lifecycle management.

### Objectives

1. Explain and use IPC with named pipes.
2. Create FIFOs with `mkfifo()` and communicate through `open()`, `read()`, `write()`, `close()`
   and `unlink()`.
3. Implement one long-running server and several independent clients.
4. Understand blocking operations and avoid hangs.
5. Handle concurrent requests safely.
6. Handle signals and clean up resources on termination.
7. Compile, run, test and debug a multi-process Linux application.

## 2. Background: named pipes

A **pipe** is a kernel-managed byte stream with a read end and a write end. An *anonymous* pipe
(`pipe()`) has no name, so only related processes (parent and child) can share it. A **named
pipe**, or FIFO, is a pipe that has a path in the file system, created by `mkfifo()`. Any process
with permission can open it by name, which makes it suitable for unrelated processes such as a
server and clients started in different terminals.

Properties that shape this project:

- **Unidirectional.** Data flows one way, so two-way conversation needs two FIFOs. This is why
  each client has a private reply FIFO in addition to the shared request FIFO.
- **Blocking `open()`.** Opening a FIFO for reading blocks until a writer appears, and vice
  versa, unless `O_NONBLOCK` is used. Careless opening is the classic cause of hangs.
- **EOF semantics.** A reader sees end-of-file when every writer has closed the FIFO.
- **Atomic small writes.** A `write()` of at most `PIPE_BUF` bytes (4096 on Linux) is guaranteed
  not to interleave with writes from other processes.
- **Persistence.** The FIFO node stays in the file system until `unlink()`ed, so programs must
  clean up after themselves.

## 3. System architecture

```text
CLIENT 1 ── request ──► ┐
CLIENT 2 ── request ──► ├─► WELL-KNOWN FIFO /tmp/os_server_fifo ──► SERVER
CLIENT 3 ── request ──► ┘
CLIENT 1 ◄── reply ──── PRIVATE FIFO /tmp/os_C101_<pid>_fifo ◄── SERVER
CLIENT 2 ◄── reply ──── PRIVATE FIFO /tmp/os_C102_<pid>_fifo ◄── SERVER
CLIENT 3 ◄── reply ──── PRIVATE FIFO /tmp/os_C103_<pid>_fifo ◄── SERVER
```

Every request carries the client ID, the client's PID and the path of its private FIFO. The server
reads the request, executes the command and writes the reply to that private FIFO. Because each
client reads only from its own FIFO, a reply can reach only the client it belongs to.

### Message format

The specification suggests a text format such as `C101|/tmp/os_C101_fifo|ADD|10 20` and permits
a fixed-size C structure. This project uses fixed-size structures (`Request` and `Response` in
`include/protocol.h`):

- reading exactly `sizeof(Request)` bytes yields exactly one message, so no parsing of
  delimiters is needed;
- `sizeof(Request)` (1360 bytes) is below `PIPE_BUF`, so one `write()` is atomic and concurrent
  clients cannot corrupt each other's messages; a `_Static_assert` enforces this at compile time;
- a magic number lets the server detect and skip garbage.

Each request also has a **type** (connect, command, disconnect) and a **sequence number** that the
server copies into the reply.

## 4. Design

### 4.1 Server (Module 1)

The server creates the well-known FIFO, opens it with `O_RDWR | O_NONBLOCK`, and runs a loop built
on `poll()` with a 500 ms timeout.

- **Why `O_RDWR`?** A read-only FIFO returns EOF whenever the last client disconnects, making a
  naive `read()` loop spin. Opening read-write keeps a writer (the server itself) present, so
  `read()` simply waits for data.
- **Why `poll()` and `O_NONBLOCK`?** The loop wakes up regularly to check the `stopping` flag set
  by the `SIGINT`/`SIGTERM` handler, giving prompt, clean shutdown, and to run housekeeping.
- **Single process.** The specification marks `fork()` optional. Commands finish in microseconds,
  so one event loop is simpler and safer: there is no shared state between processes and no
  zombie children to reap. `fork()` or threads would be the next step if commands could block.
- **Single-instance lock.** An `fcntl` lock on `<fifo>.lock` prevents two servers from sharing one
  FIFO. The kernel releases the lock if the server dies, so it cannot become stale.

### 4.2 Client (Module 2)

The client sanitises its ID, creates `/tmp/os_<id>_<pid>_fifo` with `mkfifo()` (mode `0600`),
registers with the server, then enters a prompt loop. For every command it writes one request
(non-blocking), waits for the matching reply with a timeout, and prints it. On exit, including
`Ctrl+C`, it notifies the server and removes its private FIFO.

The client also works non-interactively (`-c "ADD 10 20"` or piped input), which makes it
scriptable and testable.

### 4.3 Request and response handling (Module 3)

| Command | Behaviour |
|---------|-----------|
| `TIME` | current server time |
| `ECHO message` | returns the message |
| `ADD a b` | sum of two integers, with 64-bit overflow detection |
| `HELP` | lists the commands |
| `EXIT` | ends the client session (handled locally by the client) |
| `CALC expression` *(advanced)* | recursive-descent evaluator: `+ - * / % ^`, parentheses, unary minus; division by zero and excessive nesting are errors |
| `WHO` *(advanced)* | lists connected clients |
| `STATS` *(advanced)* | uptime, active and peak clients, commands processed, errors, rejected requests |

Invalid or malformed input produces an error reply, never a crash.

### 4.4 Multi-client support (Module 4)

- Each client has a private FIFO, so replies are routed by construction.
- Atomic fixed-size writes prevent request mixing on the shared FIFO.
- A **client registry** tracks each connected client for `WHO`/`STATS` and crash detection.
- **Sequence numbers** prevent a late reply to a timed-out request from being mistaken for the
  answer to the next one.

### 4.5 Error handling and cleanup (Module 5)

| Situation | Handling |
|-----------|----------|
| FIFO cannot be created or opened | `perror()` message, clean exit, partial resources removed |
| Server not running | client exits with status 2 immediately (non-blocking `open()`) |
| No reply arrives | client reports a timeout after 5 s (configurable) |
| Invalid command or arguments | error reply |
| Client crashes (`kill -9`) | server detects the dead PID within about 2 s, deregisters it and deletes its stale FIFO |
| Client disappears before a reply | non-blocking `open()` fails with `ENXIO`; server drops the client |
| `SIGINT`/`SIGTERM` | handlers set a flag; loops exit; FIFOs and lock file are removed |
| `SIGPIPE` | ignored, so a vanished peer cannot kill the process |

### 4.6 Synchronisation and blocking

The kernel provides the synchronisation: atomic small writes on the shared FIFO, blocking/readiness
semantics of the pipe buffer, and `poll()` for readiness notification. The server is
single-threaded, so its registry and statistics need no locks. Every call that could block
indefinitely is bounded by `O_NONBLOCK`, `poll()` timeouts, or both (see `docs/ARCHITECTURE.md`).

### 4.7 Security review

Treating FIFO paths received from clients as untrusted input led to an important finding in the
first version: the server accepted any reply path beginning with `/`. A request naming a regular
file as its "reply FIFO" made the server open that file and write over its first bytes. The impact
is limited to files writable by the server's user, but it is a *confused-deputy* flaw: the server
acts with its own privileges on behalf of a requester. Version 2 fixes it by requiring the exact
`/tmp/os_<id>_<pid>_fifo` pattern, verifying with `lstat()` that the target is a FIFO owned by the
server's user, opening with `O_NOFOLLOW`, and comparing `fstat()` with the earlier `lstat()` to
defeat swap races. Control characters in untrusted text are also neutralised so clients cannot
forge log lines. The test suite includes hostile-request tests for each case. See
`docs/ARCHITECTURE.md`, section 8.

## 5. Implementation

### 5.1 System calls and concepts used

| System call / concept | Where and why |
|-----------------------|---------------|
| `mkfifo()` | server creates the request FIFO; each client creates its reply FIFO |
| `open()` | with `O_RDWR`, `O_WRONLY`, `O_NONBLOCK`, `O_NOFOLLOW` as described above |
| `read()` / `write()` | exchange `Request` and `Response` records |
| `close()` | release descriptors |
| `unlink()` | remove FIFOs and the lock file during cleanup |
| `poll()` | wait for data with a timeout (server loop and client reply wait) |
| `sigaction()` | handle `SIGINT`/`SIGTERM`; ignore `SIGPIPE` |
| `kill(pid, 0)` | probe whether a client process still exists |
| `fcntl(F_SETLK)` | single-instance server lock |
| `lstat()` / `fstat()` | verify that reply targets are safe FIFOs |
| `fork()` / `wait()` | deliberately not used; rationale in section 4.1 |

### 5.2 Source layout

| File | Purpose |
|------|---------|
| `include/protocol.h` | message structures and constants shared by both programs |
| `src/server.c` | server loop, command execution, registry, validation, logging |
| `src/client.c` | private FIFO setup, interactive/one-shot/piped modes, timeouts |
| `tests/run_tests.sh`, `tests/send_raw.c` | integration tests and the hostile-request helper |
| `Makefile` | `make`, `make test`, `make debug`, `make clean` |

The code builds warning-free with `-std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion`.

## 6. Testing

### 6.1 Method

`tests/run_tests.sh` starts a real server on a private FIFO path and drives it with real client
processes, then checks outputs, exit codes, the activity log and the state of `/tmp`. The suite was
run with the normal build and with an AddressSanitizer + UndefinedBehaviorSanitizer build.

### 6.2 Results against the specification checklist

| Requirement | Result |
|-------------|--------|
| Server starts and creates the well-known FIFO | Pass |
| A client sends a request and receives a response | Pass |
| `ADD 10 20` returns 30 | Pass |
| `ECHO Hello` returns Hello | Pass |
| Three or more clients communicate with the server | Pass (3 clients x 40 requests, concurrently) |
| Responses reach the correct clients | Pass (each client received exactly its own replies, in order) |
| Invalid command produces an error message | Pass |
| A client can exit without terminating the server | Pass |
| Server handles an unexpected client disconnection | Pass (`SIGKILL`ed client detected and cleaned up) |
| FIFOs are cleaned up after normal termination | Pass |
| No indefinite hangs from FIFO opening or shutdown logic | Pass |

**Overall: 56 checks, 56 passed, 0 failed** (normal build and sanitizer build, no sanitizer reports).

### 6.3 Performance observation

A quick measurement on the development environment sent 5000 `ADD` requests from one client and
20,000 requests from four parallel clients with zero errors: roughly 100,000 request/response
round trips per second. This is indicative only (single machine, piped input, no tuning) but shows
that the single-process design has ample headroom for short commands.

### 6.4 Demonstration evidence

`docs/DEMO_OUTPUT.md` contains output captured from real runs: three clients communicating at the
same time, a crashed client being detected and cleaned up, a tour of every command, and a clean
shutdown. The server activity log records each request with its client ID and PID. Screenshots of
the server and three clients in separate terminals can be added to `docs/images/` for submission.

## 7. Comparison with other IPC mechanisms

| Mechanism | Related processes only? | Direction | Kernel copy | Best for |
|-----------|-------------------------|-----------|-------------|----------|
| Anonymous pipe | Yes (inherited descriptors) | One-way | Yes | parent/child pipelines |
| **Named pipe (FIFO)** | **No (named in file system)** | **One-way** | **Yes** | **simple local client/server between unrelated processes** |
| Unix domain socket | No | Two-way, connection-oriented | Yes | production local services; peer credentials |
| Shared memory | No | Any | No (zero copy) | high-volume data; needs its own synchronisation (semaphores/mutexes) |
| Message queue | No | One-way messages with priorities | Yes | discrete messages with boundaries |

FIFOs were a good fit here: they need no related-process relationship, no extra synchronisation
objects, and map directly onto the file API. Their limits are one-way flow (hence one reply FIFO
per client), no built-in client identity, and no connection concept, all of which the application
protocol had to supply.

## 8. Limitations

- Linux only; relies on POSIX FIFO semantics and `/tmp`.
- Local machine only (no network communication).
- No authentication; client ID and PID are self-declared, so the server trusts a single-user
  environment. A production design would use Unix domain sockets with `SO_PEERCRED`.
- Serial request handling: a slow command would delay others (acceptable for the supported
  commands, but would call for `fork()` or threads if commands could block).
- Fixed limits: 128 registered clients, 1 KB commands, 2 KB replies.

## 9. Conclusion

The project demonstrates a complete multi-client service built on named pipes: creating and
removing FIFOs, avoiding the blocking and EOF pitfalls of FIFO I/O, routing replies through
private channels, handling signals and crashes, and cleaning up all resources. Beyond the required
modules it adds client registration, a `CALC` command, live statistics, an activity log, reply
timeouts with sequence numbers, a scriptable client, and an automated test suite with a
sanitizer build and CI. The security review of the first version shows why data received over an
IPC channel must be treated as untrusted even on a single machine.

### Future work

- Per-client `fork()` or a thread pool for long-running commands.
- Unix domain sockets with peer credentials for authenticated clients.
- A benchmark comparing FIFOs, anonymous pipes and shared memory.
- Persistent request history and log rotation.

## 10. References

- Linux manual pages: `fifo(7)`, `pipe(7)`, `mkfifo(3)`, `open(2)`, `poll(2)`, `sigaction(2)`,
  `fcntl(2)`, `kill(2)`.
- POSIX.1-2008 specification, `write()` atomicity for pipes and FIFOs (`PIPE_BUF`).
- W. Richard Stevens and Stephen A. Rago, *Advanced Programming in the UNIX Environment*,
  chapter on IPC.
