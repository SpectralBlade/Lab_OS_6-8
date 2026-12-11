#include "worker.h"
#include "ipc.h"

#include <windows.h>
#include <stdint.h>

typedef struct worker_state {
    int id;
    int64_t left;
    int64_t right;
    uint16_t left_port;
    uint16_t right_port;
    bool running;
    LARGE_INTEGER frequency;
    LARGE_INTEGER started;
    int64_t accumulated_ticks;
} WorkerState;

static uint64_t ticks_to_ms(int64_t ticks, int64_t frequency) {
    uint64_t seconds = (uint64_t)(ticks / frequency);
    uint64_t remainder = (uint64_t)(ticks % frequency);
    return seconds * 1000 + remainder * 1000 / (uint64_t)frequency;
}

static Response handle_request(WorkerState *state, const Request *request) {
    Response reply = response_new(REPLY_INVALID);
    reply.pid = GetCurrentProcessId();
    if (request->magic != IPC_MAGIC) return reply;

    if (request->operation == OP_DIRECT_PING) {
        reply.status = REPLY_OK;
        return reply;
    }
    if (request->operation == OP_SET_CHILDREN) {
        state->left = request->left_id;
        state->right = request->right_id;
        state->left_port = request->left_port;
        state->right_port = request->right_port;
        reply.status = REPLY_OK;
        return reply;
    }
    if (request->operation != OP_ROUTE_PING &&
        request->operation != OP_ROUTE_EXEC) return reply;

    if (request->path_length > 0) {
        bool go_right = (request->path_bits & 1) != 0;
        int64_t child = go_right ? state->right : state->left;
        uint16_t child_port = go_right ? state->right_port : state->left_port;
        if (child == IPC_NO_CHILD || child_port == 0) {
            reply.status = REPLY_UNAVAILABLE;
            return reply;
        }
        Request forwarded = *request;
        forwarded.path_bits >>= 1;
        --forwarded.path_length;
        if (!mq_call(child_port, &forwarded, &reply, IPC_TIMEOUT_MS))
            reply = response_new(REPLY_UNAVAILABLE);
        return reply;
    }

    if (request->target_id != state->id) {
        reply.status = REPLY_UNAVAILABLE;
        return reply;
    }
    if (request->operation == OP_ROUTE_PING) {
        reply.status = REPLY_OK;
        return reply;
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    switch (request->timer_command) {
        case TIMER_START:
            if (!state->running) {
                state->started = now;
                state->running = true;
            }
            break;
        case TIMER_STOP:
            if (state->running) {
                state->accumulated_ticks += now.QuadPart - state->started.QuadPart;
                state->running = false;
            }
            break;
        case TIMER_TIME: {
            int64_t ticks = state->accumulated_ticks;
            if (state->running) ticks += now.QuadPart - state->started.QuadPart;
            reply.elapsed_ms = ticks_to_ms(ticks, state->frequency.QuadPart);
            break;
        }
        default:
            return reply;
    }
    reply.status = REPLY_OK;
    return reply;
}

int run_worker(int id, uint16_t port) {
    WorkerState state = {0};
    state.id = id;
    state.left = IPC_NO_CHILD;
    state.right = IPC_NO_CHILD;
    if (!QueryPerformanceFrequency(&state.frequency) || !mq_init()) return 3;
    void *server = mq_server_open(port);
    if (server == NULL) {
        mq_shutdown();
        return 3;
    }

    bool stopping = false;
    int exit_code = 0;
    while (!stopping) {
        Request request;
        int received = mq_server_receive(server, &request);
        if (received < 0) {
            exit_code = 3;
            break;
        }
        if (received == 0) continue;
        Response reply;
        if (request.magic == IPC_MAGIC && request.operation == OP_SHUTDOWN) {
            reply = response_new(REPLY_OK);
            reply.pid = GetCurrentProcessId();
            stopping = true;
        } else {
            reply = handle_request(&state, &request);
        }
        if (!mq_server_reply(server, &reply)) {
            exit_code = 3;
            break;
        }
    }

    mq_server_close(server);
    mq_shutdown();
    return exit_code;
}
