/*
 * send_raw.c - test helper that writes a hand-crafted Request to the server.
 * Used by the test suite to check that malicious or malformed requests are
 * refused (for example a response path that points at a regular file).
 *
 * Usage: send_raw <server_fifo> <pid> <response_path> <command>
 */
#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "Usage: %s <server_fifo> <pid> <response_path> <command>\n", argv[0]);
        return 1;
    }
    Request request;
    memset(&request, 0, sizeof(request));
    request.magic = REQUEST_MAGIC;
    request.type = REQ_COMMAND;
    request.seq = 1;
    request.client_pid = atoi(argv[2]);
    snprintf(request.client_id, sizeof(request.client_id), "attacker");
    snprintf(request.response_fifo, sizeof(request.response_fifo), "%s", argv[3]);
    snprintf(request.command, sizeof(request.command), "%s", argv[4]);

    int fd = open(argv[1], O_WRONLY | O_NONBLOCK);
    if (fd == -1) { perror("open server FIFO"); return 1; }
    ssize_t written = write(fd, &request, sizeof(request));
    close(fd);
    return written == (ssize_t)sizeof(request) ? 0 : 1;
}
