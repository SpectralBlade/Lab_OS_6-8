#include "ipc.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zmq.h>

static void *context;

Request request_new(int operation) {
    Request request = {0};
    request.magic = IPC_MAGIC;
    request.operation = operation;
    request.timer_command = TIMER_TIME;
    request.left_id = IPC_NO_CHILD;
    request.right_id = IPC_NO_CHILD;
    return request;
}

Response response_new(int status) {
    Response response = {0};
    response.magic = IPC_MAGIC;
    response.status = status;
    return response;
}

bool mq_init(void) {
    context = zmq_ctx_new();
    return context != NULL;
}

void mq_shutdown(void) {
    if (context != NULL) {
        zmq_ctx_term(context);
        context = NULL;
    }
}

static bool endpoint(uint16_t port, char *out, size_t capacity) {
    if (port == 0) return false;
    int written = snprintf(out, capacity, "tcp://127.0.0.1:%u", (unsigned)port);
    return written > 0 && (size_t)written < capacity;
}

static bool set_int(void *socket, int option, int value) {
    return zmq_setsockopt(socket, option, &value, sizeof(value)) == 0;
}

bool mq_call(uint16_t port, const Request *request, Response *response,
             int timeout_ms) {
    char address[40];
    void *socket;
    bool ok = false;
    if (context == NULL || request == NULL || response == NULL ||
        timeout_ms <= 0 || !endpoint(port, address, sizeof(address))) return false;

    socket = zmq_socket(context, ZMQ_REQ);
    if (socket == NULL) return false;
    if (set_int(socket, ZMQ_LINGER, 0) &&
        set_int(socket, ZMQ_IMMEDIATE, 1) &&
        set_int(socket, ZMQ_SNDTIMEO, timeout_ms) &&
        set_int(socket, ZMQ_RCVTIMEO, timeout_ms) &&
        zmq_connect(socket, address) == 0 &&
        zmq_send(socket, request, sizeof(*request), 0) == sizeof(*request) &&
        zmq_recv(socket, response, sizeof(*response), 0) == sizeof(*response) &&
        response->magic == IPC_MAGIC) ok = true;
    zmq_close(socket);
    return ok;
}

void *mq_server_open(uint16_t port) {
    char address[40];
    void *socket;
    if (context == NULL || !endpoint(port, address, sizeof(address))) return NULL;
    socket = zmq_socket(context, ZMQ_REP);
    if (socket == NULL) return NULL;
    if (!set_int(socket, ZMQ_LINGER, 0) ||
        !set_int(socket, ZMQ_RCVTIMEO, 50) ||
        !set_int(socket, ZMQ_SNDTIMEO, IPC_TIMEOUT_MS) ||
        zmq_bind(socket, address) != 0) {
        zmq_close(socket);
        return NULL;
    }
    return socket;
}

int mq_server_receive(void *server, Request *request) {
    int received = zmq_recv(server, request, sizeof(*request), 0);
    if (received < 0) return zmq_errno() == EAGAIN ? 0 : -1;
    if (received != sizeof(*request)) memset(request, 0, sizeof(*request));
    return 1;
}

bool mq_server_reply(void *server, const Response *response) {
    return zmq_send(server, response, sizeof(*response), 0) == sizeof(*response);
}

void mq_server_close(void *server) {
    if (server != NULL) zmq_close(server);
}
