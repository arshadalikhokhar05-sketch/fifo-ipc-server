/*
 * protocol.h - wire format shared by the FIFO server and client.
 *
 * Every message is a fixed-size C structure. Fixed-size records make framing
 * trivial (read N bytes = one message) and, because sizeof(Request) is smaller
 * than PIPE_BUF, POSIX guarantees that one write() of a Request is atomic even
 * when many clients write to the shared FIFO at the same time.
 */
#ifndef FIFO_PROTOCOL_H
#define FIFO_PROTOCOL_H

#include <stdint.h>

#define PROTO_VERSION 2
#define DEFAULT_SERVER_FIFO "/tmp/os_server_fifo"

/* Private response FIFOs are always created as <prefix><id>_<pid><suffix>. */
#define CLIENT_FIFO_PREFIX "/tmp/os_"
#define CLIENT_FIFO_SUFFIX "_fifo"

#define REQUEST_MAGIC 0x4F535032u  /* "OSP2" */
#define RESPONSE_MAGIC 0x4F535233u /* "OSR3" */

#define CLIENT_ID_SIZE 64
#define CLIENT_FIFO_SIZE 256
#define COMMAND_SIZE 1024
#define RESPONSE_SIZE 2048

typedef enum {
    REQ_CONNECT = 1,    /* client announces itself (registration)   */
    REQ_COMMAND = 2,    /* client sends a command to execute        */
    REQ_DISCONNECT = 3  /* client leaves cleanly (no reply is sent) */
} RequestType;

typedef enum {
    STATUS_OK = 0,
    STATUS_ERROR = 1
} ResponseStatus;

/* Client -> server, written to the well-known FIFO. */
typedef struct {
    uint32_t magic;
    uint32_t type;       /* RequestType                                   */
    uint32_t seq;        /* client-chosen sequence number, echoed back    */
    int32_t client_pid;
    char client_id[CLIENT_ID_SIZE];
    char response_fifo[CLIENT_FIFO_SIZE];
    char command[COMMAND_SIZE];
} Request;

/* Server -> client, written to that client's private FIFO. */
typedef struct {
    uint32_t magic;
    uint32_t seq;        /* copy of Request.seq, lets the client match    */
    uint32_t status;     /* ResponseStatus                                */
    char text[RESPONSE_SIZE];
} Response;

#endif /* FIFO_PROTOCOL_H */
