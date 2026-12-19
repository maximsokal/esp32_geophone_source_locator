/* The byte backlog and the bench TX gate of the PocketBeagle debug bridge. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "pb2_debug_bench_gate.h"
#include "pb2_debug_stream.h"

#define CAPACITY 37U

/* Against a reference model: the ring keeps the newest CAPACITY unread bytes and counts the rest. */
static void backlog_matches_a_reference_model(void)
{
    uint8_t ring[CAPACITY], model[CAPACITY], in[3 * CAPACITY], out[CAPACITY];
    pb2_debug_stream_t stream = {.data = ring, .capacity = CAPACITY};
    size_t model_size = 0U;
    uint64_t evicted = 0U;
    uint32_t seed = 12345U;
    uint8_t next = 0U;
    for (unsigned step = 0U; step < 20000U; ++step) {
        seed = seed * 1103515245U + 12345U;
        const size_t push = (seed >> 16) % sizeof(in);
        for (size_t i = 0U; i < push; ++i) {
            in[i] = next++;
            if (model_size == CAPACITY) {
                memmove(model, model + 1, --model_size);
                ++evicted;
            }
            model[model_size++] = in[i];
        }
        pb2_debug_stream_push(&stream, in, push);
        assert(stream.size == model_size && stream.evicted == evicted);

        seed = seed * 1103515245U + 12345U;
        const size_t want = (seed >> 16) % (CAPACITY + 5U);
        const size_t got = pb2_debug_stream_copy(&stream, out, want < sizeof(out) ? want : sizeof(out));
        assert(memcmp(out, model, got) == 0);
        const size_t eaten = (seed >> 8) % (got + 1U);
        pb2_debug_stream_consume(&stream, eaten);
        model_size -= eaten;
        memmove(model, model + eaten, model_size);
    }
    pb2_debug_stream_consume(&stream, 10U * CAPACITY);
    assert(stream.size == 0U);
}

static bool feed(pb2_debug_bench_gate_t *gate, const char *text)
{
    return pb2_debug_bench_receive(gate, (const uint8_t *)text, strlen(text));
}

static void tx_opens_only_on_a_login_prompt_at_line_start(void)
{
    pb2_debug_bench_gate_t gate = {0};
    assert(!feed(&gate, "noise BeagleBone login: ") && !gate.linux_ready);
    assert(!feed(&gate, "\nBeagleBone log"));
    assert(feed(&gate, "in: ") && gate.linux_ready);       /* split across reads */
}

static void a_reboot_closes_tx_again(void)
{
    static const char *const banners[] = {"\nU-Boot SPL 2024", "\rStarting kernel ..."};
    for (size_t i = 0U; i < 2U; ++i) {
        pb2_debug_bench_gate_t gate = {0};
        assert(feed(&gate, "BeagleBone login: ") && gate.linux_ready);
        assert(feed(&gate, banners[i]) && !gate.linux_ready);
    }
}

static void lost_bytes_close_tx_until_a_whole_new_line(void)
{
    pb2_debug_bench_gate_t gate = {0};
    assert(feed(&gate, "BeagleBone login: "));
    pb2_debug_bench_lose_sync(&gate);
    assert(!gate.linux_ready);
    assert(!feed(&gate, "BeagleBone login: ") && !gate.linux_ready);
    assert(feed(&gate, "\r\nBeagleBone login: ") && gate.linux_ready);
}

int main(void)
{
    backlog_matches_a_reference_model();
    tx_opens_only_on_a_login_prompt_at_line_start();
    a_reboot_closes_tx_again();
    lost_bytes_close_tx_until_a_whole_new_line();
    puts("PASS pb2_debug_bridge_logic");
    return 0;
}
