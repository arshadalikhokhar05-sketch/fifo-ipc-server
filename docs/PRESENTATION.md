# Presentation guide (5–10 minutes)

## Suggested slides

1. **Title and problem**: a department service that many students use at the same time.
2. **Why named pipes?** Pipes vs FIFOs: unrelated processes can connect through a path.
3. **Architecture**: one shared request FIFO, one private reply FIFO per client (use the diagram
   from the README).
4. **Message format**: fixed-size `Request`/`Response` structs, atomic writes below `PIPE_BUF`,
   sequence numbers.
5. **Pitfalls and how they are solved**: blocking `open()`, EOF busy-loop (`O_RDWR`), hangs
   (`poll()` and timeouts), cleanup (`unlink()`, signal handlers, `atexit()`).
6. **Reliability**: crashed-client detection, single-instance lock, graceful shutdown.
7. **Security finding**: the first version let a crafted reply path overwrite a file; how version 2
   validates paths. (This is a strong talking point.)
8. **Live demo** (below).
9. **Testing**: 56 automated checks, sanitizer build, CI.
10. **Limitations and future work**: no authentication, serial handling; sockets and `fork()`.

## Live demo script (about 3 minutes)

```sh
make                          # builds with no warnings
./build/server                # terminal 1
./build/client C101           # terminals 2, 3, 4 (C102, C103)
```

In the clients, run: `TIME`, `ECHO Hello`, `ADD 10 20`, `CALC (2+3)*4^2`, `FOO` (error), `WHO`,
`STATS`.

Then show the interesting OS behaviour:

1. `ls /tmp/os_*` shows the request FIFO and one private FIFO per client.
2. Run a command in all three clients at once and point at the interleaved server log: each
   client still got its own answer.
3. `kill -9` one client, wait two seconds, run `WHO`, then `ls /tmp/os_*`: the registry entry and
   the stale FIFO are gone.
4. `Ctrl+C` the server: FIFO and lock file disappear.
5. Finish with `make test` and show the pass count.

## Questions you should be ready for

| Question | Short answer |
|----------|--------------|
| Why can't one FIFO carry replies to all clients? | A FIFO is a byte stream with competing readers; any client could consume another client's reply. Private FIFOs route replies by construction. |
| Why is the server opened `O_RDWR`? | To avoid EOF (and a busy loop) when no client has the FIFO open, and to avoid blocking in `open()`. |
| Why are the requests atomic? | `write()` of at most `PIPE_BUF` bytes is not interleaved with other writers; the struct is 1360 bytes and a static assert guards it. |
| What if a client dies? | The server probes with `kill(pid, 0)` every 2 s and also reacts to `ENXIO`; it removes the entry and the stale FIFO. |
| What if the server dies? | Clients get an immediate "cannot reach the server" (non-blocking open) or a 5-second reply timeout, never a hang. |
| Why not `fork()`? | Commands take microseconds; one loop avoids shared state and zombies. `fork()` or threads would be the next step for slow commands. |
| What synchronisation is used? | The kernel's atomic pipe writes and `poll()` readiness; an `fcntl` lock guarantees one server per FIFO; the single-threaded server needs no locks. |
| FIFO vs shared memory? | Shared memory avoids copying but needs explicit synchronisation; FIFOs trade some speed for simplicity and built-in blocking. |
| What was the security bug? | The server trusted the reply path from the request, so a crafted path could make it write into an arbitrary file. Fixed by strict path validation, FIFO-only and owner checks, and `O_NOFOLLOW`. |
| Can you explain every line? | Rehearse `process_request()`, `deliver()`, and the main loop in `server.c`, and `wait_for_response()` in `client.c`. |
