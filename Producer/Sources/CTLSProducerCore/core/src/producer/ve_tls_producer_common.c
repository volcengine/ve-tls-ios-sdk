#include "ve_tls_producer_internal.h"

#include <string.h>

void ve_tls_metrics_emit(ve_tls_producer * producer, const char * name, int64_t v1, int64_t v2) {
    if (!producer || !producer->config.metrics_sink.emit) {
        return;
    }
    producer->config.metrics_sink.emit(name, v1, v2, producer->config.metrics_sink.user_param);
}

int ve_tls_latency_bucket_index(int64_t ms) {
    if (ms <= 5) return 0;
    if (ms <= 10) return 1;
    if (ms <= 50) return 2;
    if (ms <= 100) return 3;
    if (ms <= 300) return 4;
    if (ms <= 1000) return 5;
    if (ms <= 3000) return 6;
    return 7;
}

static void ve_tls_rl_update_lease_list_peak_locked(
    ve_tls_rl_byte_lease_node * head,
    double current_tokens
) {
    for (ve_tls_rl_byte_lease_node * l = head; l; l = l->next) {
        if (current_tokens > l->peak_tokens) {
            l->peak_tokens = current_tokens;
        }
    }
}

static void ve_tls_rl_update_leases_peak_locked(ve_tls_producer * producer) {
    ve_tls_rl_update_lease_list_peak_locked(producer->rl_byte_leases, producer->rl_byte_tokens);
    ve_tls_rl_update_lease_list_peak_locked(producer->rl_req_leases, producer->rl_req_tokens);
}

static void ve_tls_rl_node_link_list_locked(
    ve_tls_rl_byte_lease_node ** head_ptr,
    double current_tokens,
    ve_tls_rl_byte_lease_node * node,
    double amount
) {
    if (!head_ptr || !node) {
        return;
    }
    node->bytes = amount;
    node->peak_tokens = current_tokens;
    node->active = 1;
    node->prev = NULL;
    node->next = *head_ptr;
    if (*head_ptr) {
        (*head_ptr)->prev = node;
    }
    *head_ptr = node;
}

static void ve_tls_rl_node_unlink_list_locked(
    ve_tls_rl_byte_lease_node ** head_ptr,
    ve_tls_rl_byte_lease_node * node
) {
    if (!head_ptr || !node || !node->active) {
        return;
    }
    if (node->prev) {
        node->prev->next = node->next;
    } else if (*head_ptr == node) {
        *head_ptr = node->next;
    }
    if (node->next) {
        node->next->prev = node->prev;
    }
    node->prev = NULL;
    node->next = NULL;
    node->bytes = 0.0;
    node->active = 0;
}

static void ve_tls_rl_node_refund_list_locked(
    ve_tls_rl_byte_lease_node ** head_ptr,
    double * tokens_ptr,
    ve_tls_rl_byte_lease_node * node,
    double req_refund,
    double cap,
    int unlink_if_empty
) {
    if (!head_ptr || !tokens_ptr || !node || !node->active || req_refund <= 0.0) {
        return;
    }
    double max_refund = cap - node->peak_tokens;
    if (max_refund < 0.0) {
        max_refund = 0.0;
    }
    double actual = req_refund;
    if (actual > max_refund) {
        actual = max_refund;
    }
    if (actual > 0.0) {
        *tokens_ptr += actual;
        if (*tokens_ptr > cap) {
            *tokens_ptr = cap;
        }
        double new_node_peak = node->peak_tokens + actual;
        if (new_node_peak > cap) {
            new_node_peak = cap;
        }
        node->peak_tokens = new_node_peak;
        /* List is head=newest -> tail=oldest. Newer nodes (prev) experienced
         * this refund across their entire lifetime; older nodes (next) see
         * the shifted trajectory only from this node's timestamp onward. */
        for (ve_tls_rl_byte_lease_node * newer = node->prev; newer; newer = newer->prev) {
            newer->peak_tokens += actual;
            if (newer->peak_tokens > cap) {
                newer->peak_tokens = cap;
            }
        }
        for (ve_tls_rl_byte_lease_node * older = node->next; older; older = older->next) {
            if (new_node_peak > older->peak_tokens) {
                older->peak_tokens = new_node_peak;
            }
        }
    }
    if (req_refund >= node->bytes) {
        node->bytes = 0.0;
    } else {
        node->bytes -= req_refund;
    }
    if (unlink_if_empty && node->bytes <= 0.0) {
        ve_tls_rl_node_unlink_list_locked(head_ptr, node);
    }
}

static void ve_tls_rl_refill_locked(ve_tls_producer * producer, int64_t now) {
    int32_t rps = producer->config.rate_limit_rps;
    int32_t bps = producer->config.rate_limit_bps;
    if (producer->rl_last_ms > 0 && now > producer->rl_last_ms) {
        double dt = (double)(now - producer->rl_last_ms) / 1000.0;
        producer->rl_last_ms = now;
        if (rps > 0) {
            producer->rl_req_tokens += dt * (double)rps;
            if (producer->rl_req_tokens > (double)rps) {
                producer->rl_req_tokens = (double)rps;
            }
        }
        if (bps > 0) {
            producer->rl_byte_tokens += dt * (double)bps;
            if (producer->rl_byte_tokens > (double)bps) {
                producer->rl_byte_tokens = (double)bps;
            }
        }
    }
    ve_tls_rl_update_leases_peak_locked(producer);
}

int ve_tls_rate_limit_wait_leased_deadline(
    ve_tls_producer * producer,
    size_t bytes,
    int64_t deadline_ms,
    ve_tls_rl_byte_lease * out_lease
) {
    if (out_lease) {
        memset(out_lease, 0, sizeof(*out_lease));
    }
    if (!producer) {
        return 0;
    }
    int32_t rps = producer->config.rate_limit_rps;
    int32_t bps = producer->config.rate_limit_bps;
    if (rps <= 0 && bps <= 0) {
        return 0;
    }
    if (!producer->config.platform.time_ms) {
        return 0;
    }
    double req_need = rps > 0 ? 1.0 : 0.0;
    double byte_need = bps > 0 ? (double)bytes : 0.0;
    double effective_byte_need = (bps > 0 && byte_need > (double)bps) ? (double)bps : byte_need;
    for (;;) {
        int64_t now = producer->config.platform.time_ms();
        if (deadline_ms > 0 && now >= deadline_ms) {
            return VE_TLS_RL_WAIT_DEADLINE;
        }
        producer->config.platform.mutex_lock(producer->mutex);
        if (producer->stop) {
            producer->config.platform.mutex_unlock(producer->mutex);
            return 0;
        }
        if (producer->rl_last_ms == 0) {
            producer->rl_last_ms = now;
            producer->rl_req_tokens = rps > 0 ? (double)rps : 0.0;
            producer->rl_byte_tokens = bps > 0 ? (double)bps : 0.0;
            ve_tls_rl_update_leases_peak_locked(producer);
        } else {
            ve_tls_rl_refill_locked(producer, now);
        }
        int ok = 1;
        if (rps > 0 && producer->rl_req_tokens < req_need) {
            ok = 0;
        }
        if (bps > 0 && producer->rl_byte_tokens < effective_byte_need) {
            ok = 0;
        }
        if (ok) {
            if (rps > 0) {
                producer->rl_req_tokens -= req_need;
                if (out_lease) {
                    ve_tls_rl_node_link_list_locked(
                        &producer->rl_req_leases, producer->rl_req_tokens, &out_lease->req, req_need);
                }
            }
            if (bps > 0) {
                producer->rl_byte_tokens -= byte_need;
                if (out_lease) {
                    ve_tls_rl_node_link_list_locked(
                        &producer->rl_byte_leases, producer->rl_byte_tokens, &out_lease->base, byte_need);
                }
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            return 1;
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        int64_t step = 10;
        if (deadline_ms > 0) {
            int64_t rem = deadline_ms - now;
            if (rem <= 0) {
                return VE_TLS_RL_WAIT_DEADLINE;
            }
            if (rem < step) {
                step = rem;
            }
        }
        producer->config.platform.sleep_ms(step);
    }
}

int ve_tls_rate_limit_wait_leased(ve_tls_producer * producer, size_t bytes, ve_tls_rl_byte_lease * out_lease) {
    return ve_tls_rate_limit_wait_leased_deadline(producer, bytes, 0, out_lease);
}

int ve_tls_rate_limit_wait(ve_tls_producer * producer, size_t bytes) {
    return ve_tls_rate_limit_wait_leased(producer, bytes, NULL);
}

void ve_tls_rate_limit_adjust_bytes(
    ve_tls_producer * producer,
    ve_tls_rl_byte_lease * lease,
    size_t old_bytes,
    size_t new_bytes,
    int settle
) {
    if (!producer) {
        return;
    }
    int lease_active = lease && (lease->base.active || lease->extra.active);
    int32_t bps = producer->config.rate_limit_bps;
    if (bps <= 0) {
        if (settle && lease_active) {
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_rl_node_unlink_list_locked(&producer->rl_byte_leases, &lease->extra);
            ve_tls_rl_node_unlink_list_locked(&producer->rl_byte_leases, &lease->base);
            producer->config.platform.mutex_unlock(producer->mutex);
        }
        return;
    }
    if (old_bytes == new_bytes && !(settle && lease_active)) {
        return;
    }
    int64_t now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_rl_refill_locked(producer, now);
    if (new_bytes > old_bytes) {
        double extra = (double)(new_bytes - old_bytes);
        producer->rl_byte_tokens -= extra;
        if (lease && !settle) {
            if (!lease->extra.active) {
                ve_tls_rl_node_link_list_locked(
                    &producer->rl_byte_leases, producer->rl_byte_tokens, &lease->extra, extra);
            } else {
                lease->extra.bytes += extra;
                lease->extra.peak_tokens -= extra;
            }
        }
    } else if (new_bytes < old_bytes) {
        double remaining = (double)(old_bytes - new_bytes);
        if (lease && (lease->extra.active || lease->base.active)) {
            if (lease->extra.active && remaining > 0.0) {
                double part = remaining < lease->extra.bytes ? remaining : lease->extra.bytes;
                ve_tls_rl_node_refund_list_locked(
                    &producer->rl_byte_leases, &producer->rl_byte_tokens, &lease->extra, part, (double)bps, 1);
                remaining -= part;
            }
            if (lease->base.active && remaining > 0.0) {
                ve_tls_rl_node_refund_list_locked(
                    &producer->rl_byte_leases, &producer->rl_byte_tokens, &lease->base, remaining, (double)bps, settle);
                remaining = 0.0;
            }
        } else {
            producer->rl_byte_tokens += remaining;
            if (producer->rl_byte_tokens > (double)bps) {
                producer->rl_byte_tokens = (double)bps;
            }
            ve_tls_rl_update_leases_peak_locked(producer);
        }
    }
    if (settle && lease) {
        ve_tls_rl_node_unlink_list_locked(&producer->rl_byte_leases, &lease->extra);
        ve_tls_rl_node_unlink_list_locked(&producer->rl_byte_leases, &lease->base);
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

void ve_tls_rate_limit_refund_req(
    ve_tls_producer * producer,
    ve_tls_rl_byte_lease * lease
) {
    if (!producer || !lease) {
        return;
    }
    int32_t rps = producer->config.rate_limit_rps;
    if (rps <= 0) {
        if (lease->req.active) {
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_rl_node_unlink_list_locked(&producer->rl_req_leases, &lease->req);
            producer->config.platform.mutex_unlock(producer->mutex);
        }
        return;
    }
    if (!lease->req.active) {
        return;
    }
    int64_t now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_rl_refill_locked(producer, now);
    if (lease->req.active) {
        double amount = lease->req.bytes > 0.0 ? lease->req.bytes : 1.0;
        ve_tls_rl_node_refund_list_locked(
            &producer->rl_req_leases, &producer->rl_req_tokens, &lease->req, amount, (double)rps, 1);
        ve_tls_rl_node_unlink_list_locked(&producer->rl_req_leases, &lease->req);
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

void ve_tls_rate_limit_settle_req(
    ve_tls_producer * producer,
    ve_tls_rl_byte_lease * lease
) {
    if (!producer || !lease || !lease->req.active) {
        return;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_rl_node_unlink_list_locked(&producer->rl_req_leases, &lease->req);
    producer->config.platform.mutex_unlock(producer->mutex);
}

int ve_tls_breaker_wait_open_deadline(ve_tls_producer * producer, int64_t deadline_ms) {
    if (!producer || producer->config.breaker_fail_threshold <= 0) {
        return 0;
    }
    if (!producer->config.platform.time_ms) {
        return 0;
    }
    for (;;) {
        int64_t now = producer->config.platform.time_ms();
        if (deadline_ms > 0 && now >= deadline_ms) {
            return VE_TLS_RL_WAIT_DEADLINE;
        }
        producer->config.platform.mutex_lock(producer->mutex);
        if (producer->stop) {
            producer->config.platform.mutex_unlock(producer->mutex);
            return 0;
        }
        int64_t until = producer->breaker_open_until_ms;
        if (until == 0 || now >= until) {
            producer->config.platform.mutex_unlock(producer->mutex);
            return 0;
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        int64_t d = until - now;
        if (deadline_ms > 0) {
            int64_t rem = deadline_ms - now;
            if (rem <= 0) {
                return VE_TLS_RL_WAIT_DEADLINE;
            }
            if (rem < d) {
                d = rem;
            }
        }
        if (d > 50) {
            d = 50;
        }
        if (d < 1) {
            d = 1;
        }
        producer->config.platform.sleep_ms(d);
    }
}

void ve_tls_breaker_wait_open(ve_tls_producer * producer) {
    (void)ve_tls_breaker_wait_open_deadline(producer, 0);
}

int ve_tls_breaker_try_enter_half_open(ve_tls_producer * producer) {
    if (!producer || producer->config.breaker_fail_threshold <= 0) {
        return 1;
    }
    if (!producer->config.platform.time_ms) {
        return 1;
    }
    int64_t now = producer->config.platform.time_ms();
    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->breaker_open_until_ms == 0 || now >= producer->breaker_open_until_ms) {
        if (producer->breaker_half_open_inflight < producer->config.breaker_half_open_max_inflight) {
            producer->breaker_half_open_inflight++;
            producer->config.platform.mutex_unlock(producer->mutex);
            return 2;
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        return 0;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
    return 0;
}

void ve_tls_breaker_leave_half_open(ve_tls_producer * producer, int ok) {
    if (!producer || producer->config.breaker_fail_threshold <= 0) {
        return;
    }
    if (!producer->config.platform.time_ms) {
        return;
    }
    int64_t now = producer->config.platform.time_ms();
    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->breaker_half_open_inflight > 0) {
        producer->breaker_half_open_inflight--;
    }
    if (ok) {
        producer->breaker_consecutive_failures = 0;
        producer->breaker_open_until_ms = 0;
        producer->config.platform.mutex_unlock(producer->mutex);
        return;
    }
    producer->breaker_consecutive_failures += 1;
    if (producer->breaker_consecutive_failures >= producer->config.breaker_fail_threshold) {
        int32_t open_ms = producer->config.breaker_open_ms > 0 ? producer->config.breaker_open_ms : 30000;
        producer->breaker_open_until_ms = now + open_ms;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

void ve_tls_breaker_on_final_result(ve_tls_producer * producer, int ok) {
    if (!producer || producer->config.breaker_fail_threshold <= 0) {
        return;
    }
    if (!producer->config.platform.time_ms) {
        return;
    }
    int64_t now = producer->config.platform.time_ms();
    producer->config.platform.mutex_lock(producer->mutex);
    if (ok) {
        producer->breaker_consecutive_failures = 0;
        producer->breaker_open_until_ms = 0;
        producer->config.platform.mutex_unlock(producer->mutex);
        return;
    }
    producer->breaker_consecutive_failures += 1;
    if (producer->breaker_consecutive_failures >= producer->config.breaker_fail_threshold) {
        int32_t open_ms = producer->config.breaker_open_ms > 0 ? producer->config.breaker_open_ms : 30000;
        producer->breaker_open_until_ms = now + open_ms;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

void ve_tls_metric_inc_u64(_Atomic(uint64_t) * p, uint64_t v) {
    (void)atomic_fetch_add_explicit(p, v, memory_order_relaxed);
}

uint64_t ve_tls_metric_load_u64(_Atomic(uint64_t) * p) {
    return atomic_load_explicit(p, memory_order_relaxed);
}
