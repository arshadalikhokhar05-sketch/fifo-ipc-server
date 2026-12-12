# Demo output

Real output captured from a run of this project (server v2.0.0). Use it as a reference when you
reproduce the demo yourself; add your own screenshots to `docs/images/` if you want them in the
repository.

## 1. Three clients at the same time

Each client sent `ECHO hello from <ID>` and `ADD 10 20`. Every client received only its own replies.

```text
[C101 output]            [C102 output]            [C103 output]
hello from C101          hello from C102          hello from C103
30                       30                       30
```

Server log (requests from different clients are interleaved, replies still go to the right client):

```text
[2026-11-04 12:11:05] client C101 (pid 1215) connected; active clients now 1
[2026-11-04 12:11:05] client C102 (pid 1217) connected; active clients now 2
[2026-11-04 12:11:05] client C103 (pid 1219) connected; active clients now 3
[2026-11-04 12:11:05] [C103 pid=1219] ECHO hello from C103 -> hello from C103
[2026-11-04 12:11:05] [C102 pid=1217] ECHO hello from C102 -> hello from C102
[2026-11-04 12:11:05] [C103 pid=1219] ADD 10 20 -> 30
[2026-11-04 12:11:05] [C102 pid=1217] ADD 10 20 -> 30
[2026-11-04 12:11:05] client C102 (pid 1217) disconnected; active clients now 2
[2026-11-04 12:11:05] client C103 (pid 1219) disconnected; active clients now 1
[2026-11-04 12:11:05] [C101 pid=1215] ECHO hello from C101 -> hello from C101
[2026-11-04 12:11:05] [C101 pid=1215] ADD 10 20 -> 30
[2026-11-04 12:11:05] client C101 (pid 1215) disconnected; active clients now 0
```

## 2. A client crashes (`kill -9`)

```text
$ ./build/client -c WHO viewer
Active clients (2): C104(pid 1225) viewer(pid 1227)

$ ls /tmp/os_C104_*_fifo
/tmp/os_C104_1225_fifo

$ kill -9 1225            # client C104 dies without cleaning up
                          # ... about 2 seconds later ...
$ ./build/client -c WHO viewer
Active clients (1): viewer(pid 1230)

$ ls /tmp/os_C104_*_fifo
ls: cannot access '/tmp/os_C104_*_fifo': No such file or directory
```

Server log:

```text
[2026-11-04 12:11:08] client C104 (pid 1225) disconnected unexpectedly; active clients now 0
```

## 3. Command tour

```text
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
> WHO
Server: Active clients (1): C101(pid 1066)
> STATS
Server: Uptime 1s | active clients 1 (peak 1) | processed 6 | errors 1 | undelivered 0 | rejected 0
> HELP
Server: Commands: TIME | ECHO message | ADD a b | CALC expression | WHO | STATS | HELP | EXIT (client only)
> EXIT
Client session ended.
```

## 4. Clean shutdown

```text
[2026-11-04 12:11:09] Server stopped. Commands processed: 8, errors: 0, undelivered: 0, rejected: 0
$ ls /tmp/os_server_fifo*
ls: cannot access '/tmp/os_server_fifo*': No such file or directory
```
