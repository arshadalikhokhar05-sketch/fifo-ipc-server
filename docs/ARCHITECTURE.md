# Architecture and Protocol

## 1. Components

| Component | File | Responsibility |
|-----------|------|----------------|
| Protocol | `include/protocol.h` | Request/Response structures, FIFO naming rules, constants |
| Server | `src/server.c` | Creates the well-known FIFO, event loop, command execution, client registry, safety checks, logging |
| Client | `src/client.c` | Creates a private FIFO, registers, sends commands, matches replies, cleans up |

## 2. Communication model

```text
CLIENT 1 ── request ──► ┐
CLIENT 2 ── request ──► ├─► WELL-KNOWN FIFO (/tmp/os_server_fifo) ──► SERVER
CLIENT 3 ── request ──► ┘
CLIENT n ◄── reply ──── PRIVATE FIFO (/tmp/os_<id>_<pid>_fifo) ◄── SERVER
```

- **Many writers, one reader** on the well-known FIFO.
- **One writer (server), one reader (client)** on each private FIFO.
- The private FIFO name includes the client ID *and* the PID, so two terminals using the same
  ID still get separate channels.

## 3. Wire format

Messages are fixed-size C structures (see `protocol.h`).

**Request (client → server)**

| Field | Type | Purpose |
|-------|------|---------|
| `magic` | `uint32` | `0x4F535032` ("OSP2"); lets the server detect garbage |
| `type` | `uint32` | `REQ_CONNECT`, `REQ_COMMAND`, `REQ_DISCONNECT` |
| `seq` | `uint32` | Sequence number chosen by the client, echoed in the reply |
| `client_pid` | `int32` | Client process ID |
| `client_id` | `char[64]` | Display label, e.g. `C101` |
| `response_fifo` | `char[256]` | Path of the client's private FIFO |
| `command` | `char[1024]` | Command text, e.g. `ADD 10 20` |

**Response (server → client)**

| Field | Type | Purpose |
|-------|------|---------|
| `magic` | `uint32` | `0x4F535233` ("OSR3") |
| `seq` | `uint32` | Copy of `Request.seq` |
| `status` | `uint32` | `STATUS_OK` or `STATUS_ERROR` |
| `text` | `char[2048]` | Reply text |

The project specification suggests a text format (`C101|/tmp/os_C101_fifo|ADD|10 20`) and
explicitly allows a fixed-size C structure instead. A structure was chosen because:

1. **Framing is trivial**: reading `sizeof(Request)` bytes yields exactly one message; no
   delimiter parsing and no ambiguity if a command contains `|`.
2. **Atomicity**: POSIX guarantees that a `write()` of at most `PIPE_BUF` bytes (4096 on Linux)
   to a pipe/FIFO is not interleaved with other writers. `sizeof(Request)` is about 1.3 KB, and a
   `_Static_assert` enforces the bound at compile time.

## 4. Server design

### Startup
1. Parse options (`-f`, `-l`).
2. Take an exclusive `fcntl` lock on `<fifo>.lock`. A second server on the same path fails
   immediately with a clear message. The lock vanishes automatically if the server crashes, so a
   stale lock can never block a restart.
3. Because the lock is held, any FIFO already at the path is stale: it is replaced.
4. `mkfifo()` then `open(O_RDWR | O_NONBLOCK)`.

### Why `O_RDWR | O_NONBLOCK` and `poll()`?
- A FIFO opened read-only reports **EOF** whenever the last writer closes it, which would make a
  naive `read()` loop spin at 100% CPU between clients. Opening read-write means the server is
  always its own writer, so there is never an EOF.
- A plain blocking `open()`/`read()` would also block signal-driven shutdown. `poll()` with a
  500 ms timeout lets the loop check the `stopping` flag set by the `SIGINT`/`SIGTERM` handler,
  and gives the server a natural place to run periodic housekeeping.

### Event loop
```text
while not stopping:
    poll(request FIFO, 500 ms)
    every 2 s: reap dead clients
    read() into a buffer
    while buffer holds a full Request:
        if magic is wrong: drop one byte and retry (resynchronise)
        else process_request()
```

### Single process, no `fork()` (design decision)
The specification lists `fork()` as optional. Every command here runs in microseconds, so a
single event loop is simpler *and* safer: there is no shared mutable state between processes, no
zombie children to reap with `waitpid()`, and no risk of two handlers writing to the same FIFO.
`fork()` or threads become worthwhile only when commands can block or take long (for example
file I/O or a slow computation); the request/response protocol would not need to change.

### Client registry
A fixed table (128 entries) records PID, ID, FIFO path, connect time and request count. It powers
`WHO`/`STATS` and crash detection:

- `REQ_DISCONNECT` removes the entry (clean exit).
- Every 2 seconds the server calls `kill(pid, 0)`; `ESRCH` means the process is gone → the entry
  is removed and its stale FIFO is unlinked.
- If delivering a reply fails because nobody has the private FIFO open (`ENXIO`), the client is
  also treated as gone.
- A command from an unknown PID (for example after a server restart) auto-registers the client.

## 5. Client design

1. Sanitise the ID (letters, digits, `_`, `-`; max 32 chars) so it is safe in a file name.
2. `mkfifo()` the private FIFO (mode `0600`) and open it `O_RDWR | O_NONBLOCK`, which prevents
   EOF while waiting.
3. Send `REQ_CONNECT` and wait for the welcome. If the server is missing, exit with status 2
   instead of hanging.
4. For every command: increment `seq`, write the `Request` (non-blocking), then `poll()` for up
   to the timeout (default 5 s). Replies whose `seq` does not match are discarded.
5. On exit, send a best-effort `REQ_DISCONNECT`, close and `unlink()` the private FIFO
   (`atexit()` plus signal handlers make this run on `Ctrl+C` and `SIGTERM` too).

### Why sequence numbers?
Suppose a request times out and the server answers late. Without sequence numbers the *next*
`read()` would return that old answer and the client would display a reply to a command the user
did not just type. With them, stale replies are silently dropped.

## 6. Synchronisation

The specification asks how concurrent access to shared communication resources is coordinated.
No user-level locks are needed in the data path because the kernel provides the synchronisation:

| Resource | Mechanism |
|----------|-----------|
| Concurrent writers on the shared FIFO | `write()` of ≤ `PIPE_BUF` is atomic |
| Reader/writer rendezvous | Kernel pipe buffer; `poll()` readiness notification |
| One server per FIFO path | `fcntl(F_SETLK)` advisory lock |
| Private FIFO per client | Distinct path (`id` + `pid`), one reader and one writer |
| Registry and statistics | Single-threaded server: no concurrent access |

## 7. Blocking behaviour

Blocking operations are the classic FIFO pitfall (`open()` on a FIFO blocks until the other end
opens). Every potentially blocking call here is bounded:

| Call | How it is kept from hanging |
|------|-----------------------------|
| Server `open()` of request FIFO | `O_RDWR` (never waits for a peer) + `O_NONBLOCK` |
| Server `open()` of a client FIFO | `O_WRONLY \| O_NONBLOCK`: fails with `ENXIO` if the client is gone |
| Server `read()` | `poll()` first; `O_NONBLOCK` |
| Client `open()` of server FIFO | `O_WRONLY \| O_NONBLOCK`: fails fast if the server is gone |
| Client waiting for a reply | `poll()` with timeout |

## 8. Security considerations

FIFO paths received over the wire are untrusted input. A review of the first version found that
the server only checked that the reply path began with `/`, so a crafted request could make it
`open()` and overwrite the beginning of any file the server's user could write (for example by
sending a request whose reply path was a regular file). Version 2 closes this:

| Control | What it prevents |
|---------|------------------|
| Path must match `/tmp/os_<id>_<pid>_fifo`, no `/` after the prefix, no `..`, PID in the name must equal the request's PID | Writing outside the project's naming scheme; path traversal |
| `lstat()` must report a FIFO owned by the server's effective user | Writing into regular files, devices, or other users' FIFOs |
| `open(... O_NOFOLLOW)` then `fstat()` and compare device/inode with the earlier `lstat()` | Symlink swaps and time-of-check/time-of-use races |
| Non-blocking opens everywhere | A malicious or broken client stalling the server |
| Control characters replaced before logging or echoing | Forged log lines and terminal escape injection |
| Magic number plus byte-wise resynchronisation | A garbage writer misaligning the record stream |
| Bounded buffers, `snprintf`, `_Static_assert`, overflow-checked `ADD`, depth-limited `CALC` | Memory corruption, integer overflow, stack exhaustion |

**Known limits (documented, not hidden):** there is no authentication, and `client_pid` and
`client_id` are self-declared, so one local user could impersonate another's label. The server
FIFO is created with mode `0660` (subject to `umask`). This is appropriate for a teaching project
on a single-user machine; a production service would use Unix domain sockets with `SO_PEERCRED`.

## 9. Possible extensions

- `fork()`-per-client or a thread pool for long-running commands.
- Unix domain sockets with `SO_PEERCRED` for authenticated peers.
- Benchmark comparing FIFOs with anonymous pipes and shared memory (listed in the
  specification's advanced features).
- Persistent request history (the activity log already records every command).
