#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include "nrf_cs_cycle_runtime.h"

/* Little-endian host probe. Command and event data are separate buffers. */
#pragma pack(push, 1)
struct bt_hci_cp_disconnect { uint16_t handle; uint8_t reason; };
struct bt_hci_evt_disconn_complete { uint8_t status; uint16_t handle; uint8_t reason; };
#pragma pack(pop)
struct net_buf { uint8_t *data; };
struct bt_conn { uint8_t err; };
static struct bt_conn peer;
static bool known;
static unsigned transitions, refs;
static uint8_t wire[3];
static struct net_buf command = { wire };
#define CONFIG_BT_MAX_CONN 1
#define ARRAY_SIZE(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define BT_ACL_HANDLE_MASK 0x0fff
#define BT_HCI_OP_DISCONNECT 0x0406
#define LOG_DBG(...) ((void)0)
#define sys_cpu_to_le16(v) (v)
#define sys_le16_to_cpu(v) (v)
#define bt_hci_cmd_alloc(wait) (&command)
#define net_buf_add(b,n) (assert((n)==3), (void *)(b)->data)
#define bt_hci_cmd_send_sync(op,b,out) (assert((op)==0x0406 && (b)==&command), 0)
#define bt_conn_lookup_handle(h,t) (known && (h)==0 ? (++refs, &peer) : NULL)
#define bt_conn_set_state(c,s) (assert((c)==&peer), ++transitions)
#define bt_conn_unref(c) (assert((c)==&peer && refs==1), --refs)
#include "hci_turn.inc"

int main(void)
{
    const uint8_t reasons[] = { NRF_CS_CYCLE_RELEASE_REASON, 0x13, 0x08 };
    assert(reasons[0] == 0x15);
    disconnected_handles_reset();
    for (int i = 0; i < ARRAY_SIZE(reasons); ++i) {
        const uint8_t reason = reasons[i];
        assert(bt_hci_disconnect(0x0123, reason) == 0);
        assert(wire[0] == 0x23 && wire[1] == 1 && wire[2] == reason);
        /* Receiver uses its own valid handle zero. */
        const uint16_t handle = 0;
        uint8_t bytes[] = {1, 0, 0, reason};
        struct net_buf event = { bytes };
        known = false;
        hci_disconn_complete_prio(&event);
        assert(conn_handle_is_disconnected(handle) == 0);
        bytes[0] = 0;
        hci_disconn_complete_prio(&event);
        assert(conn_handle_is_disconnected(1) == 0);
        assert(conn_handle_is_disconnected(handle) == reason);
        assert(conn_handle_is_disconnected(handle) == 0);
        known = true;
        peer.err = 0;
        transitions = 0;
        hci_disconn_complete_prio(&event);
        assert(peer.err == reason);
        assert(transitions == 1 && refs == 0);
    }
    return 0;
}
