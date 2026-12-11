#ifndef LAB43_IPC_H
#define LAB43_IPC_H

#include <stdbool.h>
#include <stdint.h>

#define IPC_MAGIC UINT32_C(0x4C343330)
#define IPC_TIMEOUT_MS 1500
#define IPC_NO_CHILD INT64_MAX

enum operation {
    OP_DIRECT_PING = 1,
    OP_ROUTE_PING = 2,
    OP_ROUTE_EXEC = 3,
    OP_SET_CHILDREN = 4,
    OP_SHUTDOWN = 5
};

enum timer_command {
    TIMER_START = 1,
    TIMER_STOP = 2,
    TIMER_TIME = 3
};

enum reply_status {
    REPLY_OK = 0,
    REPLY_UNAVAILABLE = 1,
    REPLY_INVALID = 2
};

typedef struct request {
    uint32_t magic;
    int32_t operation;
    int32_t target_id;
    int32_t timer_command;
    uint64_t path_bits;
    uint32_t path_length;
    int64_t left_id;
    int64_t right_id;
    uint16_t left_port;
    uint16_t right_port;
} Request;

typedef struct response {
    uint32_t magic;
    int32_t status;
    uint32_t pid;
    uint64_t elapsed_ms;
} Response;

Request request_new(int operation);
Response response_new(int status);
bool mq_init(void);
void mq_shutdown(void);
bool mq_call(uint16_t port, const Request *request, Response *response,
             int timeout_ms);
void *mq_server_open(uint16_t port);
/* Returns 1 for a request, 0 for a receive timeout, -1 for a socket error. */
int mq_server_receive(void *server, Request *request);
bool mq_server_reply(void *server, const Response *response);
void mq_server_close(void *server);

#endif
