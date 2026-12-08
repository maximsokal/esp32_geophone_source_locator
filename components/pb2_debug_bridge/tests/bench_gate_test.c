#include "pb2_debug_bench_gate.h"

#include <assert.h>
#include <string.h>

static void receive(pb2_debug_bench_gate_t *gate, const char *text)
{
    (void)pb2_debug_bench_receive(gate, (const uint8_t *)text, strlen(text));
}

int main(void)
{
    pb2_debug_bench_gate_t gate = {0};
    receive(&gate, "U-Boot SPL 2026.01\r\nStarting kernel ...\r\n");
    receive(&gate, "[    0.000000] Linux version 6.12\r\n");
    receive(&gate, "U-Boot> BeagleBone login: \r\nBeagleBone log");
    assert(!gate.linux_ready);
    receive(&gate, "in:");
    assert(!gate.linux_ready);
    receive(&gate, " ");
    assert(gate.linux_ready);
    receive(&gate, "\r\n[    0.000000] Linux version 6.12\r\n");
    assert(gate.linux_ready);
    receive(&gate, "U-Boot SP");
    assert(!gate.linux_ready);
    receive(&gate, "L 2026.01\r\nStarting kernel ...\r\nBeagleBone login: ");
    assert(gate.linux_ready);
    receive(&gate, "\r\nStarting kernel ...\r\n");
    assert(!gate.linux_ready);
    receive(&gate, "BeagleBone login: ");
    assert(gate.linux_ready);
    pb2_debug_bench_lose_sync(&gate);
    receive(&gate, "BeagleBone login: ");
    assert(!gate.linux_ready);
    receive(&gate, "\r\nBeagleBone login: ");
    assert(gate.linux_ready);
}
