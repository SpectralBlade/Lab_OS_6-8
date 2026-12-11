#include "controller.h"
#include "worker.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <wchar.h>

int wmain(int argc, wchar_t **argv) {
    if (argc == 1) return run_controller();

    if (argc == 4 && wcscmp(argv[1], L"--worker") == 0) {
        wchar_t *end = NULL;
        long parsed;
        unsigned long parsed_port;
        errno = 0;
        parsed = wcstol(argv[2], &end, 10);
        if (errno != 0 || *argv[2] == L'\0' || *end != L'\0' ||
            parsed < INT_MIN || parsed > INT_MAX) {
            fputs("Invalid worker id\n", stderr);
            return 2;
        }
        errno = 0;
        parsed_port = wcstoul(argv[3], &end, 10);
        if (errno != 0 || *argv[3] == L'\0' || *end != L'\0' ||
            parsed_port == 0 || parsed_port > UINT16_MAX) {
            fputs("Invalid worker port\n", stderr);
            return 2;
        }
        return run_worker((int)parsed, (uint16_t)parsed_port);
    }

    fputs("Usage: lab_OC_06_8.exe [--worker ID PORT]\n", stderr);
    return 2;
}
