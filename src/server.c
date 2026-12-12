/*
 * server.c - FIFO (named pipe) request/response server.
 *
 * Architecture
 *   - One well-known FIFO receives fixed-size Request records from all clients.
 *   - Each client owns a private FIFO; the server writes the Response there, so
 *     replies can never be mixed up between clients.
 *   - A single-process event loop built on poll() serves all clients. Requests
 *     are tiny and CPU-bound, so one loop is simpler and safer than fork()
 *     per client (no shared-state races, no zombie processes to reap).
 *
 * Reliability and safety features
 *   - Single-instance lock (fcntl) so two servers can never fight over a FIFO.
 *   - Client registry; clients that die without saying goodbye are detected
 *     (kill(pid, 0) / ENXIO) and their stale FIFOs are removed.
 *   - The response path supplied by a client is validated before use; the
 *     server only ever writes to FIFOs it owns under /tmp/os_*.
 *   - Control characters are stripped from untrusted text before logging.
 *   - Clean shutdown on SIGINT/SIGTERM: FIFO and lock file are removed.
 */
#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define SERVER_VERSION "2.0.0"
#define MAX_CLIENTS 128
#define REAP_INTERVAL_SEC 2
#define POLL_TIMEOUT_MS 500
#define MAX_EXPR_DEPTH 64

_Static_assert(sizeof(Request) <= PIPE_BUF, "Request must fit in one atomic FIFO write");
_Static_assert(sizeof(Response) <= PIPE_BUF, "Response must fit in one atomic FIFO write");

/* ------------------------------------------------------------------------ */
/* Global state                                                              */
/* ------------------------------------------------------------------------ */

typedef struct {
    int used;
    pid_t pid;
    char id[CLIENT_ID_SIZE];
    char fifo[CLIENT_FIFO_SIZE];
    time_t since;
    unsigned long requests;
} ClientEntry;

typedef struct {
    time_t started;
    unsigned long processed;   /* commands executed                      */
    unsigned long errors;      /* commands that produced an error reply  */
    unsigned long undelivered; /* replies that could not be delivered    */
    unsigned long rejected;    /* malformed / unsafe requests dropped    */
    int peak_clients;
} Stats;

static volatile sig_atomic_t stopping = 0;
static ClientEntry clients[MAX_CLIENTS];
static Stats stats;
static FILE *log_file = NULL;

/* ------------------------------------------------------------------------ */
/* Logging                                                                   */
/* ------------------------------------------------------------------------ */

static void log_msg(const char *fmt, ...) {
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm_now;
    if (localtime_r(&now, &tm_now) == NULL ||
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm_now) == 0) {
        snprintf(stamp, sizeof(stamp), "unknown-time");
    }

    char body[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(body, sizeof(body), fmt, args);
    va_end(args);

    printf("[%s] %s\n", stamp, body);
    fflush(stdout);
    if (log_file != NULL) {
        fprintf(log_file, "[%s] %s\n", stamp, body);
        fflush(log_file);
    }
}

/* Replace control characters so untrusted text cannot forge log lines. */
static void sanitize_text(char *text) {
    for (; *text != '\0'; text++) {
        unsigned char ch = (unsigned char)*text;
        if (ch < 0x20 || ch == 0x7F) *text = '?';
    }
}

/* ------------------------------------------------------------------------ */
/* Signals                                                                   */
/* ------------------------------------------------------------------------ */

static void handle_signal(int signo) {
    (void)signo;
    stopping = 1;
}

static int install_signal_handlers(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1 || sigaction(SIGTERM, &action, NULL) == -1) {
        perror("sigaction");
        return -1;
    }
    /* A client vanishing mid-write must not kill the server. */
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL) == -1) {
        perror("sigaction(SIGPIPE)");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Client registry                                                           */
/* ------------------------------------------------------------------------ */

static int active_clients(void) {
    int count = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) count += clients[i].used;
    return count;
}

static ClientEntry *find_client(pid_t pid) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].used && clients[i].pid == pid) return &clients[i];
    }
    return NULL;
}

static ClientEntry *register_client(const Request *req) {
    ClientEntry *entry = find_client((pid_t)req->client_pid);
    if (entry == NULL) {
        for (int i = 0; i < MAX_CLIENTS && entry == NULL; i++) {
            if (!clients[i].used) entry = &clients[i];
        }
        if (entry == NULL) return NULL; /* table full */
        memset(entry, 0, sizeof(*entry));
        entry->used = 1;
        entry->pid = (pid_t)req->client_pid;
        entry->since = time(NULL);
    }
    snprintf(entry->id, sizeof(entry->id), "%s", req->client_id);
    snprintf(entry->fifo, sizeof(entry->fifo), "%s", req->response_fifo);
    int now_active = active_clients();
    if (now_active > stats.peak_clients) stats.peak_clients = now_active;
    return entry;
}

/* ------------------------------------------------------------------------ */
/* Response FIFO handling                                                    */
/* ------------------------------------------------------------------------ */

/*
 * A client tells the server where to reply. That string is untrusted input, so
 * it must look exactly like a path this project's client would create:
 *     /tmp/os_<id>_<pid>_fifo
 * Anything else (other directories, "..", sub-paths) is rejected.
 */
static int valid_response_path(const Request *req, const char **reason) {
    const char *path = req->response_fifo;
    size_t length = strnlen(path, sizeof(req->response_fifo));
    size_t prefix_len = strlen(CLIENT_FIFO_PREFIX);

    if (length == sizeof(req->response_fifo)) { *reason = "path not terminated"; return 0; }
    if (strncmp(path, CLIENT_FIFO_PREFIX, prefix_len) != 0) { *reason = "path outside allowed prefix"; return 0; }
    if (strchr(path + prefix_len, '/') != NULL) { *reason = "path contains sub-directory"; return 0; }
    if (strstr(path, "..") != NULL) { *reason = "path contains '..'"; return 0; }

    char expected_tail[48];
    snprintf(expected_tail, sizeof(expected_tail), "_%d%s", (int)req->client_pid, CLIENT_FIFO_SUFFIX);
    size_t tail_len = strlen(expected_tail);
    if (req->client_pid <= 0 || length < prefix_len + tail_len ||
        strcmp(path + length - tail_len, expected_tail) != 0) {
        *reason = "path does not match client pid";
        return 0;
    }
    return 1;
}

/* Returns 0 on success, -1 if the client is gone, -2 if the target is unsafe. */
static int deliver(const Request *req, uint32_t status, const char *text) {
    struct stat before;
    if (lstat(req->response_fifo, &before) == -1) return -1;
    if (!S_ISFIFO(before.st_mode) || before.st_uid != geteuid()) return -2;

    /* O_NONBLOCK: never hang on a client that stopped reading.
     * O_NOFOLLOW: refuse a symlink swapped in after the lstat() above. */
    int fd = open(req->response_fifo, O_WRONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd == -1) return (errno == ENXIO || errno == ENOENT) ? -1 : -2;

    struct stat after;
    if (fstat(fd, &after) == -1 || !S_ISFIFO(after.st_mode) ||
        after.st_ino != before.st_ino || after.st_dev != before.st_dev) {
        close(fd);
        return -2;
    }

    Response response;
    memset(&response, 0, sizeof(response));
    response.magic = RESPONSE_MAGIC;
    response.seq = req->seq;
    response.status = status;
    snprintf(response.text, sizeof(response.text), "%s", text);

    ssize_t written = write(fd, &response, sizeof(response));
    int saved_errno = errno;
    close(fd);
    if (written == (ssize_t)sizeof(response)) return 0;
    return (written == -1 && saved_errno != EPIPE && saved_errno != EAGAIN) ? -2 : -1;
}

/* Remove a dead client's FIFO, but only if it passes the same safety checks. */
static void remove_client_fifo(const ClientEntry *entry) {
    struct stat st;
    Request probe;
    memset(&probe, 0, sizeof(probe));
    probe.client_pid = (int32_t)entry->pid;
    snprintf(probe.response_fifo, sizeof(probe.response_fifo), "%s", entry->fifo);
    const char *reason;
    if (valid_response_path(&probe, &reason) && lstat(entry->fifo, &st) == 0 &&
        S_ISFIFO(st.st_mode) && st.st_uid == geteuid()) {
        unlink(entry->fifo);
    }
}

static void drop_client(ClientEntry *entry, const char *why) {
    log_msg("client %s (pid %d) %s; active clients now %d", entry->id, (int)entry->pid, why,
            active_clients() - 1);
    entry->used = 0;
}

static void reap_dead_clients(void) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!clients[i].used) continue;
        if (kill(clients[i].pid, 0) == -1 && errno == ESRCH) {
            remove_client_fifo(&clients[i]);
            drop_client(&clients[i], "disconnected unexpectedly");
        }
    }
}

/* ------------------------------------------------------------------------ */
/* CALC: tiny recursive-descent arithmetic evaluator                         */
/*   expr   := term   (('+' | '-') term)*                                    */
/*   term   := unary  (('*' | '/' | '%') unary)*                             */
/*   unary  := ('-' | '+') unary | power                                     */
/*   power  := primary ['^' unary]                                           */
/*   primary:= number | '(' expr ')'                                         */
/* ------------------------------------------------------------------------ */

typedef struct {
    const char *cursor;
    const char *error;
    int depth;
} Parser;

static double parse_expr(Parser *ps);

static void skip_spaces(Parser *ps) {
    while (*ps->cursor == ' ' || *ps->cursor == '\t') ps->cursor++;
}

static void fail(Parser *ps, const char *message) {
    if (ps->error == NULL) ps->error = message;
}

static double parse_primary(Parser *ps) {
    skip_spaces(ps);
    if (*ps->cursor == '(') {
        if (++ps->depth > MAX_EXPR_DEPTH) { fail(ps, "expression nested too deeply"); return 0; }
        ps->cursor++;
        double value = parse_expr(ps);
        skip_spaces(ps);
        if (*ps->cursor != ')') { fail(ps, "missing closing parenthesis"); return 0; }
        ps->cursor++;
        ps->depth--;
        return value;
    }
    if (isdigit((unsigned char)*ps->cursor) || *ps->cursor == '.') {
        char token[64];
        size_t used = 0;
        while ((isdigit((unsigned char)*ps->cursor) || *ps->cursor == '.') && used + 1 < sizeof(token)) {
            token[used++] = *ps->cursor++;
        }
        token[used] = '\0';
        char *end = NULL;
        double value = strtod(token, &end);
        if (end == token || *end != '\0') { fail(ps, "invalid number"); return 0; }
        return value;
    }
    fail(ps, *ps->cursor == '\0' ? "unexpected end of expression" : "unexpected character");
    return 0;
}

static double parse_unary(Parser *ps);

static double parse_power(Parser *ps) {
    double base = parse_primary(ps);
    skip_spaces(ps);
    if (ps->error == NULL && *ps->cursor == '^') {
        ps->cursor++;
        if (++ps->depth > MAX_EXPR_DEPTH) { fail(ps, "expression nested too deeply"); return 0; }
        double exponent = parse_unary(ps);
        ps->depth--;
        return pow(base, exponent);
    }
    return base;
}

static double parse_unary(Parser *ps) {
    skip_spaces(ps);
    if (*ps->cursor == '-' || *ps->cursor == '+') {
        char sign = *ps->cursor++;
        if (++ps->depth > MAX_EXPR_DEPTH) { fail(ps, "expression nested too deeply"); return 0; }
        double value = parse_unary(ps);
        ps->depth--;
        return sign == '-' ? -value : value;
    }
    return parse_power(ps);
}

static double parse_term(Parser *ps) {
    double value = parse_unary(ps);
    for (;;) {
        skip_spaces(ps);
        char op = *ps->cursor;
        if (ps->error != NULL || (op != '*' && op != '/' && op != '%')) return value;
        ps->cursor++;
        double right = parse_unary(ps);
        if (ps->error != NULL) return 0;
        if (op == '*') {
            value *= right;
        } else if (right == 0.0) {
            fail(ps, "division by zero");
            return 0;
        } else {
            value = (op == '/') ? value / right : fmod(value, right);
        }
    }
}

static double parse_expr(Parser *ps) {
    double value = parse_term(ps);
    for (;;) {
        skip_spaces(ps);
        char op = *ps->cursor;
        if (ps->error != NULL || (op != '+' && op != '-')) return value;
        ps->cursor++;
        double right = parse_term(ps);
        value = (op == '+') ? value + right : value - right;
    }
}

static int evaluate(const char *text, double *result, const char **error) {
    Parser ps = {.cursor = text, .error = NULL, .depth = 0};
    double value = parse_expr(&ps);
    skip_spaces(&ps);
    if (ps.error == NULL && *ps.cursor != '\0') fail(&ps, "unexpected character");
    if (ps.error == NULL && !isfinite(value)) fail(&ps, "result is not a finite number");
    if (ps.error != NULL) { *error = ps.error; return -1; }
    *result = value;
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Command execution                                                         */
/* ------------------------------------------------------------------------ */

static char *trim(char *text) {
    while (*text == ' ' || *text == '\t') text++;
    size_t length = strlen(text);
    while (length > 0 && (text[length - 1] == ' ' || text[length - 1] == '\t' ||
                          text[length - 1] == '\n' || text[length - 1] == '\r')) {
        text[--length] = '\0';
    }
    return text;
}

static uint32_t run_command(const char *raw, char *out, size_t capacity) {
    char line[COMMAND_SIZE];
    snprintf(line, sizeof(line), "%s", raw);
    char *command = trim(line);

    char *args = command;
    while (*args != '\0' && *args != ' ' && *args != '\t') args++;
    if (*args != '\0') *args++ = '\0';
    args = trim(args);

    if (strcasecmp(command, "TIME") == 0) {
        time_t now = time(NULL);
        struct tm local_time;
        if (now == (time_t)-1 || localtime_r(&now, &local_time) == NULL ||
            strftime(out, capacity, "Server time: %Y-%m-%d %H:%M:%S", &local_time) == 0) {
            snprintf(out, capacity, "Error: could not read server time.");
            return STATUS_ERROR;
        }
        return STATUS_OK;
    }

    if (strcasecmp(command, "ECHO") == 0) {
        if (*args == '\0') {
            snprintf(out, capacity, "Error: ECHO needs a message. Usage: ECHO message");
            return STATUS_ERROR;
        }
        snprintf(out, capacity, "%s", args);
        return STATUS_OK;
    }

    if (strcasecmp(command, "ADD") == 0) {
        long long left, right;
        char extra;
        if (sscanf(args, "%lld %lld %c", &left, &right, &extra) != 2) {
            snprintf(out, capacity, "Error: usage is ADD a b (two whole numbers).");
            return STATUS_ERROR;
        }
        long long sum;
        if (__builtin_add_overflow(left, right, &sum)) {
            snprintf(out, capacity, "Error: sum is outside the supported integer range.");
            return STATUS_ERROR;
        }
        snprintf(out, capacity, "%lld", sum);
        return STATUS_OK;
    }

    if (strcasecmp(command, "CALC") == 0) {
        if (*args == '\0') {
            snprintf(out, capacity, "Error: usage is CALC expression, e.g. CALC (2 + 3) * 4 ^ 2");
            return STATUS_ERROR;
        }
        double value;
        const char *error = NULL;
        if (evaluate(args, &value, &error) != 0) {
            snprintf(out, capacity, "Error: %s.", error);
            return STATUS_ERROR;
        }
        snprintf(out, capacity, "%.12g", value);
        return STATUS_OK;
    }

    if (strcasecmp(command, "WHO") == 0) {
        size_t used = (size_t)snprintf(out, capacity, "Active clients (%d):", active_clients());
        for (int i = 0; i < MAX_CLIENTS && used + 1 < capacity; i++) {
            if (!clients[i].used) continue;
            int n = snprintf(out + used, capacity - used, " %s(pid %d)", clients[i].id, (int)clients[i].pid);
            if (n < 0) break;
            used += (size_t)n;
        }
        return STATUS_OK;
    }

    if (strcasecmp(command, "STATS") == 0) {
        snprintf(out, capacity,
                 "Uptime %lds | active clients %d (peak %d) | processed %lu | errors %lu | "
                 "undelivered %lu | rejected %lu",
                 (long)(time(NULL) - stats.started), active_clients(), stats.peak_clients,
                 stats.processed, stats.errors, stats.undelivered, stats.rejected);
        return STATUS_OK;
    }

    if (strcasecmp(command, "HELP") == 0) {
        snprintf(out, capacity,
                 "Commands: TIME | ECHO message | ADD a b | CALC expression | WHO | STATS | HELP | "
                 "EXIT (client only)");
        return STATUS_OK;
    }

    if (strcasecmp(command, "EXIT") == 0 || strcasecmp(command, "QUIT") == 0) {
        snprintf(out, capacity, "EXIT closes your client session.");
        return STATUS_OK;
    }

    snprintf(out, capacity, "Error: unknown command. Type HELP to see available commands.");
    return STATUS_ERROR;
}

/* ------------------------------------------------------------------------ */
/* Request dispatch                                                          */
/* ------------------------------------------------------------------------ */

static void reply(const Request *req, ClientEntry *entry, uint32_t status, const char *text) {
    int result = deliver(req, status, text);
    if (result == 0) return;
    stats.undelivered++;
    if (result == -2) {
        stats.rejected++;
        log_msg("[%s pid=%d] reply refused: response path is not a FIFO owned by the server user",
                req->client_id, (int)req->client_pid);
    } else if (entry != NULL) {
        remove_client_fifo(entry);
        drop_client(entry, "disappeared before the reply could be delivered");
    }
}

static void process_request(const Request *incoming) {
    Request req = *incoming;
    req.client_id[sizeof(req.client_id) - 1] = '\0';
    req.response_fifo[sizeof(req.response_fifo) - 1] = '\0';
    req.command[sizeof(req.command) - 1] = '\0';
    sanitize_text(req.client_id);
    sanitize_text(req.command);

    const char *reason = NULL;
    if (req.type < REQ_CONNECT || req.type > REQ_DISCONNECT || req.client_id[0] == '\0') {
        stats.rejected++;
        log_msg("rejected malformed request (type %u)", (unsigned)req.type);
        return;
    }
    if (!valid_response_path(&req, &reason)) {
        stats.rejected++;
        log_msg("rejected request from pid %d: %s", (int)req.client_pid, reason);
        return;
    }

    ClientEntry *entry = find_client((pid_t)req.client_pid);

    if (req.type == REQ_DISCONNECT) {
        if (entry != NULL) drop_client(entry, "disconnected");
        return;
    }

    if (req.type == REQ_CONNECT) {
        entry = register_client(&req);
        if (entry == NULL) {
            reply(&req, NULL, STATUS_ERROR, "Error: server is full. Try again later.");
            return;
        }
        log_msg("client %s (pid %d) connected; active clients now %d", req.client_id,
                (int)req.client_pid, active_clients());
        char welcome[160];
        snprintf(welcome, sizeof(welcome), "Welcome %s. Server v%s, protocol %d, %d active client(s).",
                 req.client_id, SERVER_VERSION, PROTO_VERSION, active_clients());
        reply(&req, entry, STATUS_OK, welcome);
        return;
    }

    /* REQ_COMMAND. A client we never saw (e.g. the server restarted) is auto-registered. */
    if (entry == NULL) entry = register_client(&req);
    if (entry != NULL) entry->requests++;

    char response[RESPONSE_SIZE];
    uint32_t status = run_command(req.command, response, sizeof(response));
    stats.processed++;
    if (status == STATUS_ERROR) stats.errors++;

    char shown[72];
    snprintf(shown, sizeof(shown), "%.*s", (int)sizeof(shown) - 1, response);
    sanitize_text(shown);
    log_msg("[%s pid=%d] %s -> %s%s", req.client_id, (int)req.client_pid, req.command, shown,
            strlen(response) >= sizeof(shown) ? "..." : "");
    reply(&req, entry, status, response);
}

/* ------------------------------------------------------------------------ */
/* Setup and main loop                                                       */
/* ------------------------------------------------------------------------ */

static void usage(const char *program) {
    fprintf(stderr,
            "Usage: %s [-f fifo_path] [-l logfile] [-h] [-V]\n"
            "  -f fifo_path  well-known request FIFO (default %s)\n"
            "  -l logfile    also append the activity log to this file\n"
            "  -h            show this help\n"
            "  -V            show version\n",
            program, DEFAULT_SERVER_FIFO);
}

/* Take an exclusive, auto-released lock so only one server owns a FIFO path. */
static int acquire_lock(const char *lock_path) {
    int fd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
    if (fd == -1) {
        perror("open lock file");
        return -1;
    }
    struct flock lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(fd, F_SETLK, &lock) == -1) {
        if (errno == EACCES || errno == EAGAIN) {
            fprintf(stderr, "Another server is already running on this FIFO (lock: %s).\n", lock_path);
        } else {
            perror("lock server");
        }
        close(fd);
        return -1;
    }
    return fd;
}

int main(int argc, char **argv) {
    const char *fifo_path = DEFAULT_SERVER_FIFO;
    const char *log_path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "f:l:hV")) != -1) {
        switch (opt) {
        case 'f': fifo_path = optarg; break;
        case 'l': log_path = optarg; break;
        case 'V': printf("fifo-server %s (protocol %d)\n", SERVER_VERSION, PROTO_VERSION); return EXIT_SUCCESS;
        case 'h': usage(argv[0]); return EXIT_SUCCESS;
        default: usage(argv[0]); return EXIT_FAILURE;
        }
    }
    if (optind != argc) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    char lock_path[PATH_MAX];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lock", fifo_path) >= (int)sizeof(lock_path)) {
        fprintf(stderr, "FIFO path is too long.\n");
        return EXIT_FAILURE;
    }

    if (install_signal_handlers() == -1) return EXIT_FAILURE;

    if (log_path != NULL) {
        log_file = fopen(log_path, "a");
        if (log_file == NULL) {
            perror("open log file");
            return EXIT_FAILURE;
        }
    }

    int lock_fd = acquire_lock(lock_path);
    if (lock_fd == -1) return EXIT_FAILURE;

    /* We hold the lock, so any FIFO already at this path is stale: replace it. */
    struct stat st;
    if (lstat(fifo_path, &st) == 0) {
        if (!S_ISFIFO(st.st_mode)) {
            fprintf(stderr, "%s exists but is not a FIFO. Remove it and restart.\n", fifo_path);
            close(lock_fd);
            return EXIT_FAILURE;
        }
        unlink(fifo_path);
    }
    if (mkfifo(fifo_path, 0660) == -1) {
        perror("mkfifo server FIFO");
        unlink(lock_path);
        close(lock_fd);
        return EXIT_FAILURE;
    }

    /* O_RDWR keeps the FIFO open while no client is connected, so read() never
     * sees EOF and poll() never spins; O_NONBLOCK lets the loop check `stopping`. */
    int fifo_fd = open(fifo_path, O_RDWR | O_NONBLOCK);
    if (fifo_fd == -1) {
        perror("open server FIFO");
        unlink(fifo_path);
        unlink(lock_path);
        close(lock_fd);
        return EXIT_FAILURE;
    }

    stats.started = time(NULL);
    log_msg("Server v%s running (pid %d). Request FIFO: %s", SERVER_VERSION, (int)getpid(), fifo_path);
    log_msg("Press Ctrl+C to stop the server.");

    unsigned char buffer[sizeof(Request) * 16];
    size_t buffered = 0;
    time_t last_reap = time(NULL);

    while (!stopping) {
        struct pollfd pfd = {.fd = fifo_fd, .events = POLLIN};
        int ready = poll(&pfd, 1, POLL_TIMEOUT_MS);
        if (ready == -1) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        time_t now = time(NULL);
        if (now - last_reap >= REAP_INTERVAL_SEC) {
            reap_dead_clients();
            last_reap = now;
        }
        if (ready == 0 || !(pfd.revents & POLLIN)) continue;

        ssize_t count = read(fifo_fd, buffer + buffered, sizeof(buffer) - buffered);
        if (count == -1) {
            if (errno == EAGAIN || errno == EINTR) continue;
            perror("read server FIFO");
            break;
        }
        buffered += (size_t)count;

        while (buffered >= sizeof(Request)) {
            uint32_t magic;
            memcpy(&magic, buffer, sizeof(magic));
            if (magic != REQUEST_MAGIC) { /* resynchronise one byte at a time */
                memmove(buffer, buffer + 1, --buffered);
                stats.rejected++;
                continue;
            }
            Request request;
            memcpy(&request, buffer, sizeof(request));
            memmove(buffer, buffer + sizeof(request), buffered - sizeof(request));
            buffered -= sizeof(request);
            process_request(&request);
        }
    }

    close(fifo_fd);
    if (unlink(fifo_path) == -1 && errno != ENOENT) perror("unlink server FIFO");
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].used) remove_client_fifo(&clients[i]);
    }
    log_msg("Server stopped. Commands processed: %lu, errors: %lu, undelivered: %lu, rejected: %lu",
            stats.processed, stats.errors, stats.undelivered, stats.rejected);
    unlink(lock_path);
    close(lock_fd);
    if (log_file != NULL) fclose(log_file);
    return EXIT_SUCCESS;
}
