/*
 * client.c - interactive and scriptable client for the FIFO server.
 *
 * Each client creates a private FIFO (/tmp/os_<id>_<pid>_fifo), registers with
 * the server through the well-known FIFO, then sends commands and waits for the
 * reply on its private FIFO. Replies carry the request's sequence number, so a
 * late answer to an earlier (timed-out) request is discarded instead of being
 * mistaken for the answer to the current one.
 *
 * Modes
 *   interactive : ./client C101                (prompt, "Server: ..." replies)
 *   one-shot    : ./client -c "ADD 10 20" C101 (prints only the reply)
 *   piped       : printf 'TIME\nHELP\n' | ./client C101
 *
 * Exit codes: 0 success, 1 error reply / usage, 2 server unreachable, 3 timeout.
 */
#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_ID_LENGTH 32
#define DEFAULT_TIMEOUT_SEC 5

#define EXIT_UNREACHABLE 2
#define EXIT_TIMEOUT 3

_Static_assert(sizeof(Request) <= PIPE_BUF, "Request must fit in one atomic FIFO write");
_Static_assert(sizeof(Response) <= PIPE_BUF, "Response must fit in one atomic FIFO write");

typedef enum { SEND_OK = 0, SEND_ERROR_REPLY = 1, SEND_FAILED = -1, SEND_TIMEOUT = -2 } SendResult;

static volatile sig_atomic_t stopping = 0;
static char response_fifo[CLIENT_FIFO_SIZE];
static const char *server_fifo = DEFAULT_SERVER_FIFO;
static int response_fd = -1;
static int timeout_ms = DEFAULT_TIMEOUT_SEC * 1000;
static uint32_t next_seq = 1;
static int interactive = 0;

static void cleanup(void) {
    if (response_fifo[0] != '\0') unlink(response_fifo);
}

static void handle_signal(int signo) {
    (void)signo;
    stopping = 1;
}

static int install_signal_handlers(void) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal; /* no SA_RESTART: blocking calls return EINTR */
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) == -1 || sigaction(SIGTERM, &action, NULL) == -1) {
        perror("sigaction");
        return -1;
    }
    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL) == -1) {
        perror("sigaction(SIGPIPE)");
        return -1;
    }
    return 0;
}

/* Keep only characters that are safe inside a file name. */
static void make_client_id(const char *provided, char *output, size_t capacity) {
    size_t used = 0;
    for (size_t i = 0; provided[i] != '\0' && used + 1 < capacity && used < MAX_ID_LENGTH; i++) {
        unsigned char ch = (unsigned char)provided[i];
        if (isalnum(ch) || ch == '_' || ch == '-') output[used++] = (char)ch;
    }
    if (used == 0) snprintf(output, capacity, "client");
    else output[used] = '\0';
}

static long elapsed_ms(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000L + (now.tv_nsec - start->tv_nsec) / 1000000L;
}

/* Write one Request to the shared FIFO. Never blocks if the server is gone. */
static int write_request(const Request *request) {
    int server_fd = open(server_fifo, O_WRONLY | O_NONBLOCK);
    if (server_fd == -1) {
        if (errno == ENOENT || errno == ENXIO) {
            fprintf(stderr, "Cannot reach the server on %s. Start ./server first.\n", server_fifo);
        } else {
            perror("open server FIFO");
        }
        return -1;
    }
    ssize_t written = write(server_fd, request, sizeof(*request));
    int saved_errno = errno;
    close(server_fd);
    if (written == (ssize_t)sizeof(*request)) return 0;
    if (written == -1 && saved_errno == EAGAIN) fprintf(stderr, "Server FIFO is busy. Please retry.\n");
    else if (written == -1) fprintf(stderr, "write server FIFO: %s\n", strerror(saved_errno));
    else fprintf(stderr, "Request was not written completely. Please retry.\n");
    return -1;
}

static void fill_request(Request *request, uint32_t type, const char *client_id, const char *command) {
    memset(request, 0, sizeof(*request));
    request->magic = REQUEST_MAGIC;
    request->type = type;
    request->seq = next_seq++;
    request->client_pid = (int32_t)getpid();
    snprintf(request->client_id, sizeof(request->client_id), "%s", client_id);
    snprintf(request->response_fifo, sizeof(request->response_fifo), "%s", response_fifo);
    snprintf(request->command, sizeof(request->command), "%s", command);
}

/* Wait for the Response whose seq matches; discard stale or corrupt records. */
static SendResult wait_for_response(uint32_t seq, Response *out) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);

    for (;;) {
        long remaining = timeout_ms - elapsed_ms(&start);
        if (remaining <= 0) return SEND_TIMEOUT;

        struct pollfd pfd = {.fd = response_fd, .events = POLLIN};
        int ready = poll(&pfd, 1, (int)remaining);
        if (ready == -1) {
            if (errno == EINTR) {
                if (stopping) return SEND_FAILED;
                continue;
            }
            perror("poll response FIFO");
            return SEND_FAILED;
        }
        if (ready == 0) return SEND_TIMEOUT;

        ssize_t count = read(response_fd, out, sizeof(*out));
        if (count == -1) {
            if (errno == EAGAIN || errno == EINTR) continue;
            perror("read response FIFO");
            return SEND_FAILED;
        }
        if (count != (ssize_t)sizeof(*out) || out->magic != RESPONSE_MAGIC) continue;
        if (out->seq != seq) continue; /* late reply to an older request */
        out->text[sizeof(out->text) - 1] = '\0';
        return out->status == STATUS_OK ? SEND_OK : SEND_ERROR_REPLY;
    }
}

static SendResult transact(uint32_t type, const char *client_id, const char *command, Response *response) {
    Request request;
    fill_request(&request, type, client_id, command);
    if (write_request(&request) == -1) return SEND_FAILED;
    SendResult result = wait_for_response(request.seq, response);
    if (result == SEND_TIMEOUT) {
        fprintf(stderr, "No server response within %d seconds.\n", timeout_ms / 1000);
    }
    return result;
}

static void print_reply(const Response *response, SendResult result) {
    if (result == SEND_OK || result == SEND_ERROR_REPLY) {
        if (interactive) printf("Server: %s\n", response->text);
        else printf("%s\n", response->text);
        fflush(stdout);
    }
}

static void say_goodbye(const char *client_id) {
    Request request;
    fill_request(&request, REQ_DISCONNECT, client_id, "EXIT");
    /* Best effort: if the server is already gone there is nobody to tell. */
    int server_fd = open(server_fifo, O_WRONLY | O_NONBLOCK);
    if (server_fd != -1) {
        ssize_t ignored = write(server_fd, &request, sizeof(request));
        (void)ignored;
        close(server_fd);
    }
}

static void usage(const char *program) {
    fprintf(stderr,
            "Usage: %s [-f server_fifo] [-t seconds] [-c command] [client-id]\n"
            "  -f server_fifo  well-known request FIFO (default %s)\n"
            "  -t seconds      reply timeout (default %d)\n"
            "  -c command      send one command, print the reply and exit\n"
            "  -h              show this help\n",
            program, DEFAULT_SERVER_FIFO, DEFAULT_TIMEOUT_SEC);
}

static int exit_code_for(SendResult result) {
    switch (result) {
    case SEND_OK: return EXIT_SUCCESS;
    case SEND_ERROR_REPLY: return EXIT_FAILURE;
    case SEND_TIMEOUT: return EXIT_TIMEOUT;
    default: return EXIT_UNREACHABLE;
    }
}

int main(int argc, char **argv) {
    const char *one_shot = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "f:t:c:h")) != -1) {
        switch (opt) {
        case 'f': server_fifo = optarg; break;
        case 'c': one_shot = optarg; break;
        case 't': {
            char *end = NULL;
            long seconds = strtol(optarg, &end, 10);
            if (end == optarg || *end != '\0' || seconds < 1 || seconds > 3600) {
                fprintf(stderr, "Invalid timeout: use 1-3600 seconds.\n");
                return EXIT_FAILURE;
            }
            timeout_ms = (int)(seconds * 1000);
            break;
        }
        case 'h': usage(argv[0]); return EXIT_SUCCESS;
        default: usage(argv[0]); return EXIT_FAILURE;
        }
    }
    if (argc - optind > 1) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (install_signal_handlers() == -1) return EXIT_FAILURE;
    atexit(cleanup);

    interactive = one_shot == NULL && isatty(STDIN_FILENO);

    char client_id[CLIENT_ID_SIZE];
    make_client_id(optind < argc ? argv[optind] : "client", client_id, sizeof(client_id));

    int length = snprintf(response_fifo, sizeof(response_fifo), CLIENT_FIFO_PREFIX "%s_%ld" CLIENT_FIFO_SUFFIX,
                          client_id, (long)getpid());
    if (length < 0 || (size_t)length >= sizeof(response_fifo)) {
        fprintf(stderr, "Client FIFO path is too long.\n");
        response_fifo[0] = '\0';
        return EXIT_FAILURE;
    }
    if (mkfifo(response_fifo, 0600) == -1) {
        perror("mkfifo client FIFO");
        response_fifo[0] = '\0';
        return EXIT_FAILURE;
    }

    /* O_RDWR: we are our own writer, so the FIFO never reports EOF while we wait. */
    response_fd = open(response_fifo, O_RDWR | O_NONBLOCK);
    if (response_fd == -1) {
        perror("open client FIFO");
        return EXIT_FAILURE;
    }

    Response response;
    SendResult result = transact(REQ_CONNECT, client_id, "CONNECT", &response);
    if (result == SEND_FAILED || result == SEND_TIMEOUT) {
        close(response_fd);
        return exit_code_for(result);
    }
    if (result == SEND_ERROR_REPLY) {
        print_reply(&response, result);
        close(response_fd);
        return EXIT_FAILURE;
    }

    int exit_code = EXIT_SUCCESS;

    if (one_shot != NULL) {
        result = transact(REQ_COMMAND, client_id, one_shot, &response);
        print_reply(&response, result);
        exit_code = exit_code_for(result);
    } else {
        if (interactive) printf("Connected as %s. Type HELP for commands, EXIT to quit.\n", client_id);
        char input[COMMAND_SIZE];
        while (!stopping) {
            if (interactive) {
                printf("> ");
                fflush(stdout);
            }
            if (fgets(input, sizeof(input), stdin) == NULL) {
                if (feof(stdin)) break;
                if (errno == EINTR) {
                    clearerr(stdin);
                    continue;
                }
                perror("fgets");
                break;
            }
            size_t input_length = strlen(input);
            if (input_length > 0 && input[input_length - 1] != '\n' && !feof(stdin)) {
                int ch;
                while ((ch = getchar()) != '\n' && ch != EOF) {}
                fprintf(stderr, "Command is too long (maximum %d characters).\n", COMMAND_SIZE - 1);
                continue;
            }
            while (input_length > 0 && (input[input_length - 1] == '\n' || input[input_length - 1] == '\r')) {
                input[--input_length] = '\0';
            }
            if (input_length == 0) continue;
            if (strcasecmp(input, "EXIT") == 0 || strcasecmp(input, "QUIT") == 0) {
                if (interactive) printf("Client session ended.\n");
                break;
            }
            result = transact(REQ_COMMAND, client_id, input, &response);
            print_reply(&response, result);
            if (result == SEND_FAILED && !stopping) exit_code = EXIT_UNREACHABLE;
            if (result == SEND_TIMEOUT) exit_code = EXIT_TIMEOUT;
        }
    }

    say_goodbye(client_id);
    close(response_fd);
    return exit_code;
}
