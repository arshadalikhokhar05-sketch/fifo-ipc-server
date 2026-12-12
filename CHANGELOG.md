# Changelog

## 2.0.0
- Project restructured into `src/`, `include/`, `tests/`, `docs/`; binaries now build into `build/`.
- Protocol v2: request types (connect / command / disconnect), sequence numbers and a typed response.
- New commands: `CALC`, `WHO`, `STATS`; command names are case-insensitive.
- Client registry, crashed-client detection and stale-FIFO cleanup.
- Single-instance server lock; activity log (`-l`); `-f` option to choose the FIFO path.
- Scriptable client (`-c`, piped input, exit codes, `-t` timeout).
- Security hardening: response-path validation, FIFO-only and ownership checks, `O_NOFOLLOW`,
  log-injection protection, resynchronisation after garbage input.
- 56-check integration test suite, sanitizer build, GitHub Actions CI.

## 1.0.0
- Original semester project: server and client with `TIME`, `ECHO`, `ADD`, `HELP`, `EXIT`.
