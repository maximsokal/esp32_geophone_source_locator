/* NCS returns void even on early termination. Count successful callbacks
 * against each advertised subevent, including the terminal one. */
struct ras_progress {
    uint8_t remaining;
    bool header_ok;
    bool terminal;
    bool saw_step;
    bool failed;
};

static bool checked_ranging_header(struct ras_ranging_header *header, void *context)
{
    struct ras_progress *p = context;
    p->header_ok = report_ranging_header(header, &s_de_report);
    return p->header_ok;
}

static bool checked_subevent(struct ras_subevent_header *header, void *context)
{
    struct ras_progress *p = context;
    if (!p->header_ok || p->terminal || p->remaining || !header ||
        header->subevent_done_status != 0U || header->ranging_done_status > 1U ||
        header->ranging_abort_reason || header->subevent_abort_reason) {
        p->failed = true;
        return false;
    }
    p->remaining = header->num_steps_reported;
    p->terminal = header->ranging_done_status == 0U;
    return true;
}

static bool checked_step(struct bt_le_cs_subevent_step *local,
                         struct bt_le_cs_subevent_step *peer, void *context)
{
    struct ras_progress *p = context;
    if (!p->remaining || !report_step_data(local, peer, &s_de_report)) {
        p->failed = true;
        return false;
    }
    --p->remaining;
    p->saw_step = true;
    return true;
}
