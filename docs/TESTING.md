# Testing

Run everything with:

```sh
make test      # builds, starts a real server on a private FIFO, drives it with real clients
make debug     # rebuild with AddressSanitizer + UBSan
make test      # same suite under the sanitizers
```

The suite (`tests/run_tests.sh`) uses a unique server FIFO per run, so it never interferes with a
server you have running on the default path. It performs **56 checks**; all pass with both the
normal and the sanitizer builds.

## Specification checklist

| Requirement | Test(s) in `run_tests.sh` | Result |
|-------------|---------------------------|--------|
| Server starts and creates the well-known FIFO | "server starts and creates the well-known FIFO", "server is running" | Pass |
| A client sends a request and receives a response | every command test | Pass |
| `ADD 10 20` returns 30 | "ADD 10 20 returns 30" | Pass |
| `ECHO Hello` returns Hello | "ECHO Hello returns Hello" | Pass |
| Three or more clients can communicate | "Multiple clients" (C101, C102, C103 in parallel, 40 requests each) | Pass |
| Responses reach the correct clients | each client receives exactly its own 40 replies, in order, with zero foreign replies | Pass |
| Invalid command gives an error message | "invalid command gives an error message", exit status 1 | Pass |
| A client can exit without terminating the server | "server still running/answers after a client exits" | Pass |
| Server handles an unexpected client disconnection | "Unexpected client disconnect" (client killed with `SIGKILL`; server detects it, removes it from the registry and deletes its stale FIFO) | Pass |
| FIFOs are cleaned up after normal termination | "clients remove their private FIFOs", "well-known FIFO removed", "lock file removed" | Pass |
| Application does not hang because of FIFO opening or shutdown logic | "client does not hang without a server"; server exits on `SIGTERM`; all test calls run under `timeout` | Pass |

## Additional coverage

| Group | Checks |
|-------|--------|
| Server lifecycle | second server on the same FIFO refused, first one unaffected |
| Commands | negative numbers, preserved spacing in `ECHO`, `TIME` format, `HELP`, case-insensitivity |
| `CALC` | precedence, parentheses, power, unary minus, division, modulo, division by zero, dangling operator, 200-level nesting, invalid characters |
| Error handling | missing/extra/non-numeric `ADD` arguments, 64-bit overflow, empty `ECHO`, `STATS` |
| Security | reply path pointing at a regular file, a symlink, a path outside `/tmp/os_*`, `..` traversal, PID mismatch; victim files stay intact; control characters neutralised; log injection impossible; raw garbage bytes on the FIFO do not break the server |
| Shutdown | clean exit status on `SIGTERM`, FIFO and lock removed, activity log written, summary logged |
| No server | client exits with status 2 in under 3 seconds |

## Manual demonstration (for the presentation)

1. Terminal 1: `./build/server`
2. Terminals 2-4: `./build/client C101`, `C102`, `C103`
3. In each client run `TIME`, `ECHO Hello`, `ADD 10 20`, `CALC (2+3)*4^2`, `HELP`, `FOO`
4. In any client run `WHO` and `STATS`
5. Close one client with `Ctrl+C` or `kill -9 <pid>`; wait 2 s; run `WHO` elsewhere
6. `ls /tmp/os_*` before and after to show FIFO creation and cleanup
7. `Ctrl+C` the server and show that `/tmp/os_server_fifo` is gone

## Known gaps

- The suite targets Linux; it is not run on macOS or WSL1 (WSL2 behaves like Linux).
- Stress tests cover 3 clients x 40 requests. A heavier load test (dozens of clients) would be a
  useful extension.
