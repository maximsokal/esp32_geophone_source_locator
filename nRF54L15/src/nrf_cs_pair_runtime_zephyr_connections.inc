static void connected_cb(struct bt_conn *conn, uint8_t err)
{
    nrf_cs_step_t step;

    if (conn == s_outgoing_conn) {
        if (!runtime_active_step(&step)) {
            if (err != 0U) {
                bt_conn_unref(s_outgoing_conn);
                s_outgoing_conn = NULL;
                s_outgoing_connected = false;
                atomic_set(&s_disconnect_retry_pending, 0);
                (void)runtime_start_advertising();
                return;
            }
            s_outgoing_connected = true;
            struct bt_conn *out_conn = s_outgoing_conn;
            int disc_err = bt_conn_disconnect(out_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
            if (s_outgoing_conn == out_conn) {
                if (disc_err == -ENOTCONN) {
                    bt_conn_unref(s_outgoing_conn);
                    s_outgoing_conn = NULL;
                    s_outgoing_connected = false;
                    if (s_incoming_conn == NULL) {
                        atomic_set(&s_disconnect_retry_pending, 0);
                    }
                    (void)runtime_start_advertising();
                } else if (disc_err != 0 && disc_err != -EALREADY) {
                    atomic_set(&s_disconnect_retry_pending, 1);
                    if (reschedule_cs_work(&s_adv_retry_work, K_MSEC(50)) < 0) {
                        (void)submit_cs_work(&s_event_work);
                    }
                }
            }
            return;
        }
        if (err != 0U) {
            const uint8_t phase = (uint8_t)nrf_cs_pair_adapter_phase(&s_adapter);
            nrf_log_runtime_zephyr_append_event(NRF_LOG_EVENT_CS_CONNECT_FAILED,
                step.attempt_id, err | ((uint32_t)phase << 8U));
            bt_conn_unref(s_outgoing_conn);
            s_outgoing_conn = NULL;
            s_outgoing_connected = false;
            /* Cancelled creates complete through connected(err), without disconnected(). */
            runtime_post_event(RUNTIME_EVENT_CONNECT_FAILED, &step, phase, (int)err, NULL);
            return;
        }

        s_outgoing_connected = true;
        if (nrf_cs_pair_adapter_phase(&s_adapter) == NRF_CS_PAIR_PHASE_CLEANUP) {
            /* Creation may win the race with cancellation; release the live link too. */
            (void)op_cleanup(NULL);
            return;
        }
        runtime_post_event(RUNTIME_EVENT_CONNECTED, &step, 0U, 0, NULL);
        return;
    }

    if (err != 0U) {
        return;
    }
    s_advertising = false;
    if (atomic_get(&s_radio_enabled) == 0 || atomic_get(&s_incoming_disconnect_pending) != 0 ||
        atomic_get(&s_execute_pending) != 0 || nrf_cs_pair_adapter_is_active(&s_adapter) ||
        s_outgoing_conn != NULL || s_scanning || s_incoming_conn != NULL) {
        int disc_err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        if (disc_err != 0 && disc_err != -EALREADY && disc_err != -ENOTCONN) {
            if (s_incoming_conn == NULL) {
                s_incoming_conn = bt_conn_ref(conn);
            }
            atomic_set(&s_disconnect_retry_pending, 1);
            if (reschedule_cs_work(&s_adv_retry_work, K_MSEC(50)) < 0) {
                (void)submit_cs_work(&s_event_work);
            }
        }
        return;
    }

    s_incoming_conn = bt_conn_ref(conn);
    atomic_set(&s_incoming_activity_ms, (atomic_val_t)k_uptime_get_32());
    atomic_set(&s_incoming_activity_seen, 1);
    if (runtime_post_event(RUNTIME_EVENT_INCOMING_CONNECTED, NULL, 0U, 0, conn) == -ENOSPC) {
        atomic_set(&s_incoming_activity_seen, 0);
        int disc_err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
        if (s_incoming_conn == conn) {
            if (disc_err == -ENOTCONN) {
                bt_conn_unref(s_incoming_conn);
                s_incoming_conn = NULL;
                atomic_set(&s_reflector_procedure_active, 0);
                if (s_outgoing_conn == NULL) {
                    atomic_set(&s_disconnect_retry_pending, 0);
                }
                (void)runtime_start_advertising();
            } else if (disc_err != 0 && disc_err != -EALREADY) {
                atomic_set(&s_disconnect_retry_pending, 1);
                if (reschedule_cs_work(&s_adv_retry_work, K_MSEC(50)) < 0) {
                    (void)submit_cs_work(&s_event_work);
                }
            }
        }
    }
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
    nrf_cs_step_t step;

    if (conn == s_outgoing_conn) {
        bool has_step = runtime_active_step(&step);
        const uint8_t phase = (uint8_t)nrf_cs_pair_adapter_phase(&s_adapter);
        /* Keep the callback evidence even when the work queue overflows. */
        nrf_log_runtime_zephyr_append_event(NRF_LOG_EVENT_CS_DISCONNECTED,
            has_step ? step.attempt_id : 0U, reason | ((uint32_t)phase << 8U));
        bt_conn_unref(s_outgoing_conn);
        s_outgoing_conn = NULL;
        s_outgoing_connected = false;
        if (s_incoming_conn == NULL) {
            atomic_set(&s_disconnect_retry_pending, 0);
        }
        if (has_step) {
            runtime_post_event(RUNTIME_EVENT_DISCONNECTED, &step, phase, (int)reason, NULL);
        } else {
            (void)runtime_start_advertising();
        }
        return;
    }

    if (conn == s_incoming_conn) {
        nrf_log_runtime_zephyr_append_event(NRF_LOG_EVENT_CS_INCOMING_DISCONNECTED, 0U, reason);
        if (atomic_get(&s_incoming_disconnect_pending) == 0) {
            atomic_set(&s_incoming_disconnect_pending, (atomic_val_t)reason + 1);
        }
        atomic_set(&s_incoming_activity_ms, (atomic_val_t)k_uptime_get_32());
        bt_conn_unref(s_incoming_conn);
        s_incoming_conn = NULL;
        if (s_outgoing_conn == NULL) {
            atomic_set(&s_disconnect_retry_pending, 0);
        }
        atomic_set(&s_reflector_procedure_active, 0);
        /* The reason is the initiator's: NRF_CS_CYCLE_RELEASE_REASON means "that was my last attempt here". */
        runtime_post_event(RUNTIME_EVENT_INCOMING_DISCONNECTED, NULL, reason, (int)reason, NULL);
        return;
    }
    (void)runtime_start_advertising();
}

