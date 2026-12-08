#include "pb2_debug_bench_gate.h"

#include <string.h>

bool pb2_debug_bench_receive(pb2_debug_bench_gate_t *gate, const uint8_t *data, size_t size)
{
    static const char login[] = "BeagleBone login: ";
    static const char uboot[] = "U-Boot ";
    static const char kernel[] = "Starting kernel";
    bool changed = false;

    for (size_t i = 0; i < size; ++i) {
        const uint8_t byte = data[i];
        if (byte == '\r' || byte == '\n') {
            gate->prefix_len = 0;
            continue;
        }
        if (gate->prefix_len == sizeof(gate->prefix)) {
            continue;
        }
        gate->prefix[gate->prefix_len++] = (char)byte;
        const size_t length = gate->prefix_len;
        if (!gate->linux_ready && length == sizeof(login) - 1 &&
            memcmp(gate->prefix, login, length) == 0) {
            gate->linux_ready = true;
            changed = true;
        } else if (gate->linux_ready &&
                   ((length == sizeof(uboot) - 1 && memcmp(gate->prefix, uboot, length) == 0) ||
                    (length == sizeof(kernel) - 1 && memcmp(gate->prefix, kernel, length) == 0))) {
            gate->linux_ready = false;
            changed = true;
        }
    }
    return changed;
}

void pb2_debug_bench_lose_sync(pb2_debug_bench_gate_t *gate)
{
    gate->linux_ready = false;
    gate->prefix_len = sizeof(gate->prefix);
}
