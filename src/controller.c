#include "controller.h"
#include "ipc.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct node {
    int id;
    DWORD pid;
    uint16_t port;
    HANDLE process;
    HANDLE last_event;
    size_t parent;
    size_t left;
    size_t right;
    size_t subtree_size;
} Node;

#define NO_NODE SIZE_MAX

typedef struct controller Controller;

typedef struct exec_job {
    Controller *controller;
    int id;
    int timer_command;
    HANDLE previous_event;
    HANDLE done_event;
    HANDLE thread;
} ExecJob;

struct controller {
    Node *nodes;
    size_t count;
    size_t capacity;
    ExecJob **jobs;
    size_t job_count;
    size_t job_capacity;
    CRITICAL_SECTION output_lock;
    bool broken;
};

static void print_line(Controller *controller, const char *line) {
    EnterCriticalSection(&controller->output_lock);
    puts(line);
    fflush(stdout);
    LeaveCriticalSection(&controller->output_lock);
}

static bool parse_id(const char *text, int *out) {
    char *end = NULL;
    long value;
    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || text[0] == '\0' || *end != '\0' ||
        value < INT_MIN || value > INT_MAX) return false;
    *out = (int)value;
    return true;
}

static size_t find_index(const Controller *controller, int id) {
    for (size_t i = 0; i < controller->count; ++i)
        if (controller->nodes[i].id == id) return i;
    return controller->count;
}

static Request routed_request(const Node *nodes, size_t index,
                              int operation, int timer_command) {
    Request request = request_new(operation);
    request.target_id = nodes[index].id;
    request.timer_command = timer_command;
    while (index != 0 && request.path_length < 64) {
        size_t parent = nodes[index].parent;
        request.path_bits = (request.path_bits << 1) |
                            (nodes[parent].right == index);
        ++request.path_length;
        index = parent;
    }
    return request;
}

static bool route(const Node *nodes, size_t count,
                  size_t index, int operation, int timer_command, Response *reply) {
    if (count == 0 || index >= count) return false;
    Request request = routed_request(nodes, index, operation, timer_command);
    return mq_call(nodes[0].port, &request, reply, IPC_TIMEOUT_MS) &&
           reply->status == REPLY_OK;
}

static bool set_children(const Node *node, int64_t left, uint16_t left_port,
                         int64_t right, uint16_t right_port) {
    Request request = request_new(OP_SET_CHILDREN);
    Response reply;
    request.left_id = left;
    request.right_id = right;
    request.left_port = left_port;
    request.right_port = right_port;
    return mq_call(node->port, &request, &reply, IPC_TIMEOUT_MS) &&
           reply.status == REPLY_OK;
}

static bool apply_order(const Node *nodes, size_t count) {
    bool all_ok = true;
    for (size_t i = 0; i < count; ++i) {
        int64_t left = nodes[i].left != NO_NODE
            ? nodes[nodes[i].left].id : IPC_NO_CHILD;
        int64_t right = nodes[i].right != NO_NODE
            ? nodes[nodes[i].right].id : IPC_NO_CHILD;
        uint16_t left_port = nodes[i].left != NO_NODE
            ? nodes[nodes[i].left].port : 0;
        uint16_t right_port = nodes[i].right != NO_NODE
            ? nodes[nodes[i].right].port : 0;
        if (!set_children(&nodes[i], left, left_port, right, right_port)) all_ok = false;
    }
    return all_ok;
}

static size_t insertion_parent(const Node *nodes, size_t count, bool *right) {
    size_t current = 0;
    if (count == 0) return NO_NODE;
    for (;;) {
        size_t left = nodes[current].left;
        size_t right_index = nodes[current].right;
        size_t left_size = left == NO_NODE ? 0 : nodes[left].subtree_size;
        size_t right_size = right_index == NO_NODE ? 0 : nodes[right_index].subtree_size;
        *right = right_size < left_size;
        size_t next = *right ? right_index : left;
        if (next == NO_NODE) return current;
        current = next;
    }
}

static void attach_node(Node *nodes, size_t index, size_t parent, bool right) {
    nodes[index].parent = parent;
    nodes[index].left = NO_NODE;
    nodes[index].right = NO_NODE;
    nodes[index].subtree_size = 1;
    if (parent == NO_NODE) return;
    if (right) nodes[parent].right = index;
    else nodes[parent].left = index;
    for (size_t current = parent; current != NO_NODE; current = nodes[current].parent)
        ++nodes[current].subtree_size;
}

static void stop_process(Node *node) {
    if (node->process == NULL) return;
    Request request = request_new(OP_SHUTDOWN);
    Response reply;
    mq_call(node->port, &request, &reply, 500);
    if (WaitForSingleObject(node->process, 1000) == WAIT_TIMEOUT) {
        TerminateProcess(node->process, 1);
        WaitForSingleObject(node->process, 1000);
    }
    CloseHandle(node->process);
    node->process = NULL;
}

static uint16_t allocate_port(void) {
    SOCKET socket_handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in address = {0};
    int address_size = sizeof(address);
    uint16_t port = 0;
    if (socket_handle == INVALID_SOCKET) return 0;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(socket_handle, (struct sockaddr *)&address, sizeof(address)) == 0 &&
        getsockname(socket_handle, (struct sockaddr *)&address, &address_size) == 0)
        port = ntohs(address.sin_port);
    closesocket(socket_handle);
    return port;
}

static bool start_process(int id,
                          Node *node, char *error, size_t error_cap) {
    wchar_t executable[MAX_PATH];
    wchar_t command_line[MAX_PATH + 128];
    DWORD length = GetModuleFileNameW(NULL, executable, MAX_PATH);
    int written;
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION information = {0};
    Request ping = request_new(OP_DIRECT_PING);
    Response reply;
    if (length == 0 || length == MAX_PATH) {
        snprintf(error, error_cap, "GetModuleFileNameW failed");
        return false;
    }
    node->port = allocate_port();
    if (node->port == 0) {
        snprintf(error, error_cap, "Cannot allocate a local TCP port");
        return false;
    }
    written = swprintf(command_line, MAX_PATH + 128,
                       L"\"%ls\" --worker %d %u",
                       executable, id, (unsigned)node->port);
    if (written < 0 || written >= MAX_PATH + 128) {
        snprintf(error, error_cap, "Worker command line is too long");
        return false;
    }
    startup.cb = sizeof(startup);
    if (!CreateProcessW(executable, command_line, NULL, NULL, FALSE, 0,
                        NULL, NULL, &startup, &information)) {
        snprintf(error, error_cap, "CreateProcessW failed (Win32 %lu)",
                 (unsigned long)GetLastError());
        return false;
    }
    CloseHandle(information.hThread);
    node->id = id;
    node->pid = information.dwProcessId;
    node->process = information.hProcess;
    node->last_event = NULL;
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (mq_call(node->port, &ping, &reply, 100) &&
            reply.status == REPLY_OK) return true;
        if (WaitForSingleObject(node->process, 0) == WAIT_OBJECT_0) {
            DWORD exit_code = 0;
            GetExitCodeProcess(node->process, &exit_code);
            snprintf(error, error_cap, "Worker exited with code %lu",
                     (unsigned long)exit_code);
            break;
        }
        Sleep(20);
    }
    if (error[0] == '\0')
        snprintf(error, error_cap, "Worker did not open its ZeroMQ endpoint");
    stop_process(node);
    return false;
}

static bool reserve_nodes(Controller *controller, size_t needed) {
    if (needed <= controller->capacity) return true;
    size_t capacity = controller->capacity ? controller->capacity * 2 : 8;
    while (capacity < needed) capacity *= 2;
    Node *nodes = (Node *)realloc(controller->nodes, capacity * sizeof(Node));
    if (nodes == NULL) return false;
    controller->nodes = nodes;
    controller->capacity = capacity;
    return true;
}

static void create_node(Controller *controller, int id) {
    char line[256];
    char error[128] = {0};
    Node node = {0};
    size_t index = controller->count;
    bool right = false;
    size_t parent = insertion_parent(controller->nodes, index, &right);
    if (find_index(controller, id) != controller->count) {
        print_line(controller, "Error: Already exists");
        return;
    }
    if (controller->broken) {
        print_line(controller, "Error: Topology needs restart");
        return;
    }
    if (!reserve_nodes(controller, index + 1)) {
        print_line(controller, "Error: Out of memory");
        return;
    }
    if (index > 0) {
        Response reply;
        if (!route(controller->nodes, index, parent,
                   OP_ROUTE_PING, TIMER_TIME, &reply)) {
            print_line(controller, "Error: Parent is unavailable");
            return;
        }
    }
    if (!start_process(id, &node, error, sizeof(error))) {
        snprintf(line, sizeof(line), "Error: %s", error);
        print_line(controller, line);
        return;
    }
    if (index > 0) {
        size_t left_index = controller->nodes[parent].left;
        size_t right_index = controller->nodes[parent].right;
        int64_t left = right ? controller->nodes[left_index].id : id;
        uint16_t left_port = right ? controller->nodes[left_index].port : node.port;
        int64_t right_id = right ? id :
            (right_index == NO_NODE ? IPC_NO_CHILD : controller->nodes[right_index].id);
        uint16_t right_port = right ? node.port :
            (right_index == NO_NODE ? 0 : controller->nodes[right_index].port);
        if (!set_children(&controller->nodes[parent], left, left_port,
                          right_id, right_port)) {
            stop_process(&node);
            print_line(controller, "Error: Parent is unavailable");
            return;
        }
    }
    controller->nodes[index] = node;
    attach_node(controller->nodes, index, parent, right);
    ++controller->count;
    snprintf(line, sizeof(line), "Ok: %lu", (unsigned long)node.pid);
    print_line(controller, line);
}

static void remove_node(Controller *controller, int id) {
    size_t index = find_index(controller, id);
    if (index == controller->count) {
        print_line(controller, "Error: Not found");
        return;
    }
    if (controller->broken) {
        print_line(controller, "Error: Topology needs restart");
        return;
    }
    for (size_t i = 0; i < controller->count; ++i) {
        Response reply;
        if (!route(controller->nodes, controller->count, i,
                   OP_ROUTE_PING, TIMER_TIME, &reply)) {
            if (controller->nodes[i].id == id) {
                print_line(controller, "Error: Node is unavailable");
            } else {
                char line[128];
                snprintf(line, sizeof(line),
                         "Error: Cannot rebalance; node %d is unavailable",
                         controller->nodes[i].id);
                print_line(controller, line);
            }
            return;
        }
    }

    size_t next_count = controller->count - 1;
    Node *next = next_count == 0 ? NULL : (Node *)malloc(next_count * sizeof(Node));
    if (next_count > 0 && next == NULL) {
        print_line(controller, "Error: Out of memory");
        return;
    }
    size_t copied = 0;
    for (size_t i = 0; i < controller->count; ++i) {
        if (i == index) continue;
        next[copied] = controller->nodes[i];
        bool right = false;
        size_t parent = insertion_parent(next, copied, &right);
        attach_node(next, copied, parent, right);
        ++copied;
    }
    if (!apply_order(next, next_count)) {
        if (!apply_order(controller->nodes, controller->count))
            controller->broken = true;
        print_line(controller, controller->broken
            ? "Error: Reconfiguration failed; topology needs restart"
            : "Error: Reconfiguration failed");
        free(next);
        return;
    }
    Node victim = controller->nodes[index];
    stop_process(&victim);
    if (next_count > 0) memcpy(controller->nodes, next, next_count * sizeof(Node));
    controller->count = next_count;
    free(next);
    print_line(controller, "Ok");
}

static void execute(Controller *controller, int id, int timer_command) {
    char line[256];
    size_t index = find_index(controller, id);
    Response reply;
    if (index == controller->count) {
        snprintf(line, sizeof(line), "Error:%d: Not found", id);
    } else if (controller->broken) {
        snprintf(line, sizeof(line), "Error:%d: Topology needs restart", id);
    } else if (!route(controller->nodes, controller->count, index,
                      OP_ROUTE_EXEC, timer_command, &reply)) {
        snprintf(line, sizeof(line), "Error:%d: Node is unavailable", id);
    } else if (timer_command == TIMER_TIME) {
        snprintf(line, sizeof(line), "Ok:%d: %llu", id,
                 (unsigned long long)reply.elapsed_ms);
    } else {
        snprintf(line, sizeof(line), "Ok:%d", id);
    }
    print_line(controller, line);
}

static unsigned __stdcall exec_thread(void *argument) {
    ExecJob *job = (ExecJob *)argument;
    if (job->previous_event != NULL)
        WaitForSingleObject(job->previous_event, INFINITE);
    execute(job->controller, job->id, job->timer_command);
    SetEvent(job->done_event);
    return 0;
}

static bool reserve_jobs(Controller *controller, size_t needed) {
    if (needed <= controller->job_capacity) return true;
    size_t capacity = controller->job_capacity ? controller->job_capacity * 2 : 8;
    while (capacity < needed) capacity *= 2;
    ExecJob **jobs = (ExecJob **)realloc(controller->jobs,
                                         capacity * sizeof(ExecJob *));
    if (jobs == NULL) return false;
    controller->jobs = jobs;
    controller->job_capacity = capacity;
    return true;
}

static void dispatch_exec(Controller *controller, int id, int timer_command) {
    size_t index = find_index(controller, id);
    if (index == controller->count || controller->broken) {
        execute(controller, id, timer_command);
        return;
    }
    if (!reserve_jobs(controller, controller->job_count + 1)) {
        print_line(controller, "Error: Out of memory");
        return;
    }
    ExecJob *job = (ExecJob *)calloc(1, sizeof(*job));
    if (job == NULL) {
        print_line(controller, "Error: Out of memory");
        return;
    }
    job->controller = controller;
    job->id = id;
    job->timer_command = timer_command;
    job->previous_event = controller->nodes[index].last_event;
    job->done_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (job->done_event == NULL) {
        free(job);
        print_line(controller, "Error: CreateEventW failed");
        return;
    }
    job->thread = (HANDLE)_beginthreadex(NULL, 0, exec_thread, job, 0, NULL);
    if (job->thread == NULL) {
        CloseHandle(job->done_event);
        free(job);
        print_line(controller, "Error: _beginthreadex failed");
        return;
    }
    controller->nodes[index].last_event = job->done_event;
    controller->jobs[controller->job_count++] = job;
}

static void finish_jobs(Controller *controller) {
    for (size_t i = 0; i < controller->job_count; ++i)
        WaitForSingleObject(controller->jobs[i]->thread, INFINITE);
    for (size_t i = 0; i < controller->job_count; ++i) {
        ExecJob *job = controller->jobs[i];
        CloseHandle(job->thread);
        CloseHandle(job->done_event);
        free(job);
    }
    controller->job_count = 0;
    for (size_t i = 0; i < controller->count; ++i)
        controller->nodes[i].last_event = NULL;
}

static int compare_ids(const void *left, const void *right) {
    int a = *(const int *)left;
    int b = *(const int *)right;
    return (a > b) - (a < b);
}

static void ping_all(Controller *controller) {
    if (controller->count == 0) {
        print_line(controller, "Ok: -1");
        return;
    }
    int *unavailable = (int *)malloc(controller->count * sizeof(int));
    char *line = (char *)malloc(16 + controller->count * 12);
    if (unavailable == NULL || line == NULL) {
        free(unavailable);
        free(line);
        print_line(controller, "Error: Out of memory");
        return;
    }
    size_t count = 0;
    for (size_t i = 0; i < controller->count; ++i) {
        Response reply;
        if (!route(controller->nodes, controller->count, i,
                   OP_ROUTE_PING, TIMER_TIME, &reply))
            unavailable[count++] = controller->nodes[i].id;
    }
    if (count == 0) {
        print_line(controller, "Ok: -1");
    } else {
        qsort(unavailable, count, sizeof(int), compare_ids);
        size_t offset = (size_t)sprintf(line, "Ok: ");
        for (size_t i = 0; i < count; ++i)
            offset += (size_t)sprintf(line + offset, "%s%d",
                                      i == 0 ? "" : ";", unavailable[i]);
        print_line(controller, line);
    }
    free(line);
    free(unavailable);
}

int run_controller(void) {
    Controller controller = {0};
    char line[512];
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) {
        fputs("Error: WSAStartup failed\n", stderr);
        return 3;
    }
    if (!mq_init()) {
        fputs("Error: ZeroMQ context creation failed\n", stderr);
        WSACleanup();
        return 3;
    }
    InitializeCriticalSection(&controller.output_lock);

    while (fgets(line, sizeof(line), stdin) != NULL) {
        char *tokens[5] = {0};
        size_t count = 0;
        char *token;
        if (strchr(line, '\n') == NULL && !feof(stdin)) {
            int ch;
            while ((ch = getchar()) != '\n' && ch != EOF) {}
            print_line(&controller, "Error: Input line is too long");
            continue;
        }
        token = strtok(line, " \t\r\n");
        while (token != NULL && count < 5) {
            tokens[count++] = token;
            token = strtok(NULL, " \t\r\n");
        }
        if (token != NULL) {
            print_line(&controller, "Error: Too many arguments");
            continue;
        }
        if (count == 0) continue;
        if (strcmp(tokens[0], "exit") == 0 && count == 1) break;

        if (strcmp(tokens[0], "create") == 0) {
            int id, parent;
            if ((count != 2 && count != 3) ||
                !parse_id(tokens[1], &id) ||
                (count == 3 && !parse_id(tokens[2], &parent))) {
                print_line(&controller, "Error: Usage: create id [parent]");
                continue;
            }
            finish_jobs(&controller);
            create_node(&controller, id); 
        } else if (strcmp(tokens[0], "remove") == 0) {
            int id;
            if (count != 2 || !parse_id(tokens[1], &id)) {
                print_line(&controller, "Error: Usage: remove id");
                continue;
            }
            finish_jobs(&controller);
            remove_node(&controller, id);
        } else if (strcmp(tokens[0], "exec") == 0) {
            int id, command;
            if (count != 3 || !parse_id(tokens[1], &id)) {
                print_line(&controller, "Error: Usage: exec id start|stop|time");
                continue;
            }
            if (strcmp(tokens[2], "start") == 0) command = TIMER_START;
            else if (strcmp(tokens[2], "stop") == 0) command = TIMER_STOP;
            else if (strcmp(tokens[2], "time") == 0) command = TIMER_TIME;
            else {
                char message[128];
                snprintf(message, sizeof(message), "Error:%d: Unknown subcommand", id);
                print_line(&controller, message);
                continue;
            }
            dispatch_exec(&controller, id, command);
        } else if (strcmp(tokens[0], "pingall") == 0 && count == 1) {
            ping_all(&controller);
        } else {
            print_line(&controller, "Error: Unknown command");
        }
    }

    finish_jobs(&controller);
    for (size_t i = 0; i < controller.count; ++i)
        stop_process(&controller.nodes[i]);
    free(controller.jobs);
    free(controller.nodes);
    DeleteCriticalSection(&controller.output_lock);
    mq_shutdown();
    WSACleanup();
    return 0;
}
