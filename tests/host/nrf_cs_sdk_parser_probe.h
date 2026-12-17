/* The SDK advances a pointer. The rest of the probe uses inline arrays. */
static bool real_parser;
static unsigned sdk_warnings;
struct sdk_cursor { uint8_t *data; uint16_t len; };
struct bt_hci_le_cs_step_data_mode_0_initiator { uint8_t bytes[5]; };
enum bt_conn_le_cs_role { PROBE_INITIATOR=0 };
typedef bool (*bt_ras_rreq_ranging_header_cb_t)(struct ras_ranging_header *,void *);
typedef probe_sub_cb_t bt_ras_rreq_subevent_header_cb_t;
typedef bool (*bt_ras_rreq_step_data_cb_t)(struct bt_le_cs_subevent_step *,struct bt_le_cs_subevent_step *,void *);
static void *sdk_pull(struct sdk_cursor *buf,size_t n)
{
    assert(n<=buf->len);
    void *ptr=buf->data;
    buf->data+=n;
    buf->len = (uint16_t)(buf->len - n);
    return ptr;
}
#define net_buf_simple sdk_cursor
#define net_buf_simple_pull_mem sdk_pull
#define net_buf_simple_pull sdk_pull
#define net_buf_simple_pull_u8(buf) (*(uint8_t *)sdk_pull(buf,1))
#define bt_ras_rreq_rd_subevent_data_parse sdk_parse
#define BIT(n) (1U << (n))
#undef LOG_WRN
#define LOG_WRN(...) (++sdk_warnings)
#define LOG_DBG(...) ((void)0)
#define LOG_INF(...) ((void)0)
#include "sdk_parser.inc"
#undef LOG_DBG
#undef LOG_INF
#undef LOG_WRN
#define LOG_WRN(...) ((void)0)
#undef BIT
#undef bt_ras_rreq_rd_subevent_data_parse
#undef net_buf_simple_pull_u8
#undef net_buf_simple_pull
#undef net_buf_simple_pull_mem
#undef net_buf_simple
