#include "ve_tls_producer_internal.h"
#include "ve_tls_persistent.h"
#include "ve_tls_pb_validation.h"
#include "ve_tls_hash.h"
#include "ve_tls_sign.h"
#include "ve_tls_version.h"
#include "ve_tls_alloc.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>

#if defined(VE_TLS_PB_TEST_HOOKS)
void (*ve_tls_test_after_rewrite_copy)(ve_tls_send_task * task, unsigned char * send_pb, size_t send_pb_size);
void (*ve_tls_test_after_rewrite_compress)(ve_tls_send_task * task, unsigned char * send_pb, size_t send_pb_size, unsigned char * send_wire, size_t send_wire_size);
void (*ve_tls_test_after_rewrite_wire_lock)(ve_tls_send_task * task, unsigned char * send_wire, size_t send_wire_size);
#endif

#define VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS (5LL * 60LL * 1000LL)
#define VE_TLS_PERSISTENT_RETRY_CYCLE_EXPONENT_CAP 64

static int ve_tls_sender_pop_send_queue_task(ve_tls_producer * producer, ve_tls_send_task * task, int wait_ms) {
    if (!producer || !task) {
        return -1;
    }
    int rc = ve_tls_send_queue_pop(&producer->send_queue, task, wait_ms);
    if (rc == 0) {
        ve_tls_producer_move_send_task_to_inflight(producer, task);
    }
    return rc;
}

static int ve_tls_sender_pop_send_queue_task_waked(
    ve_tls_producer * producer,
    ve_tls_send_task * task,
    int wait_ms,
    uint64_t expected_wake_seq
) {
    if (!producer || !task) {
        return -1;
    }
    int rc = ve_tls_send_queue_pop_waked(&producer->send_queue, task, wait_ms, expected_wake_seq);
    if (rc == 0) {
        ve_tls_producer_move_send_task_to_inflight(producer, task);
    }
    return rc;
}

static void ve_tls_sender_release_task(ve_tls_producer * producer, ve_tls_send_task * task) {
    if (!task) {
        return;
    }
    ve_tls_producer_release_inflight_task_bytes(producer, task);
    ve_tls_send_task_free(task);
}

static void ve_tls_sender_fast_finish_task(ve_tls_producer * producer, ve_tls_send_task * task) {
    ve_tls_sender_release_task(producer, task);
    (void)__atomic_fetch_sub(&producer->fast_inflight, 1, __ATOMIC_RELEASE);
    if (producer && producer->mutex) {
        producer->config.platform.mutex_lock(producer->mutex);
        if (producer->send_cond) {
            producer->config.platform.cond_broadcast(producer->send_cond);
        }
        producer->config.platform.mutex_unlock(producer->mutex);
    }
}

static void ve_tls_sender_notify_send_cond(ve_tls_producer * producer) {
    if (!producer || !producer->mutex) {
        return;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->send_cond) {
        producer->config.platform.cond_broadcast(producer->send_cond);
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

static void ve_tls_sender_heartbeat_persistent(ve_tls_producer * producer) {
    if (producer && producer->persistent) {
        (void)ve_tls_persistent_heartbeat_if_due(producer->persistent, 0);
    }
}

static int ve_tls_key_rate_limit_reserve(ve_tls_producer * producer, ve_tls_key_queue * q, size_t bytes, int64_t now_ms, int64_t * next_ready_ms) {
    if (!producer || !q) {
        return 1;
    }
    int32_t rps = producer->config.key_rate_limit_rps;
    int32_t bps = producer->config.key_rate_limit_bps;
    if (rps <= 0 && bps <= 0) {
        return 1;
    }
    double req_need = rps > 0 ? 1.0 : 0.0;
    double byte_need = bps > 0 ? (double)bytes : 0.0;
    double effective_byte_need = (bps > 0 && byte_need > (double)bps) ? (double)bps : byte_need;
    producer->config.platform.mutex_lock(producer->mutex);
    if (q->rl_last_ms == 0) {
        q->rl_last_ms = now_ms;
        q->rl_req_tokens = rps > 0 ? (double)rps : 0.0;
        q->rl_byte_tokens = bps > 0 ? (double)bps : 0.0;
    } else if (now_ms > q->rl_last_ms) {
        double dt = (double)(now_ms - q->rl_last_ms) / 1000.0;
        q->rl_last_ms = now_ms;
        if (rps > 0) {
            q->rl_req_tokens += dt * (double)rps;
            if (q->rl_req_tokens > (double)rps) {
                q->rl_req_tokens = (double)rps;
            }
        }
        if (bps > 0) {
            q->rl_byte_tokens += dt * (double)bps;
            if (q->rl_byte_tokens > (double)bps) {
                q->rl_byte_tokens = (double)bps;
            }
        }
    }
    int ok = 1;
    if (rps > 0 && q->rl_req_tokens < req_need) {
        ok = 0;
    }
    if (bps > 0 && q->rl_byte_tokens < effective_byte_need) {
        ok = 0;
    }
    if (ok) {
        if (rps > 0) {
            q->rl_req_tokens -= req_need;
            q->rl_charge_peak_reqs = q->rl_req_tokens;
            q->rl_req_charge_active = 1;
        }
        if (bps > 0) {
            q->rl_byte_tokens -= byte_need;
            q->rl_charge_peak_bytes = q->rl_byte_tokens;
            q->rl_charge_active = 1;
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        return 1;
    }
    int64_t wait_ms = 10;
    if (rps > 0 && q->rl_req_tokens < req_need) {
        double exact = ((req_need - q->rl_req_tokens) * 1000.0) / (double)rps;
        int64_t t = (int64_t)exact;
        if ((double)t < exact) t++;
        if (t > wait_ms) wait_ms = t;
    }
    if (bps > 0 && q->rl_byte_tokens < effective_byte_need) {
        double exact = ((effective_byte_need - q->rl_byte_tokens) * 1000.0) / (double)bps;
        int64_t t = (int64_t)exact;
        if ((double)t < exact) t++;
        if (t > wait_ms) wait_ms = t;
    }
    if (next_ready_ms) {
        *next_ready_ms = now_ms + wait_ms;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
    return 0;
}

static void ve_tls_key_rate_limit_adjust_bytes(
    ve_tls_producer * producer,
    ve_tls_key_queue * q,
    size_t old_bytes,
    size_t new_bytes,
    int64_t now_ms,
    int settle
) {
    if (!producer || !q) {
        return;
    }
    int32_t bps = producer->config.key_rate_limit_bps;
    if (bps <= 0) {
        if (settle && q->rl_charge_active) {
            producer->config.platform.mutex_lock(producer->mutex);
            q->rl_charge_active = 0;
            producer->config.platform.mutex_unlock(producer->mutex);
        }
        return;
    }
    if (old_bytes == new_bytes && !(settle && q->rl_charge_active)) {
        return;
    }
    int32_t rps = producer->config.key_rate_limit_rps;
    producer->config.platform.mutex_lock(producer->mutex);
    if (q->rl_last_ms > 0 && now_ms > q->rl_last_ms) {
        double dt = (double)(now_ms - q->rl_last_ms) / 1000.0;
        q->rl_last_ms = now_ms;
        if (rps > 0) {
            q->rl_req_tokens += dt * (double)rps;
            if (q->rl_req_tokens > (double)rps) {
                q->rl_req_tokens = (double)rps;
            }
        }
        q->rl_byte_tokens += dt * (double)bps;
        if (q->rl_byte_tokens > (double)bps) {
            q->rl_byte_tokens = (double)bps;
        }
    }
    if (q->rl_charge_active && q->rl_byte_tokens > q->rl_charge_peak_bytes) {
        q->rl_charge_peak_bytes = q->rl_byte_tokens;
    }
    if (q->rl_req_charge_active && q->rl_req_tokens > q->rl_charge_peak_reqs) {
        q->rl_charge_peak_reqs = q->rl_req_tokens;
    }
    if (new_bytes > old_bytes) {
        double extra = (double)(new_bytes - old_bytes);
        q->rl_byte_tokens -= extra;
        if (q->rl_charge_active) {
            q->rl_charge_peak_bytes -= extra;
        }
    } else if (new_bytes < old_bytes) {
        double refund = (double)(old_bytes - new_bytes);
        if (q->rl_charge_active) {
            double max_refund = (double)bps - q->rl_charge_peak_bytes;
            if (max_refund < 0.0) {
                max_refund = 0.0;
            }
            if (refund > max_refund) {
                refund = max_refund;
            }
        }
        q->rl_byte_tokens += refund;
        if (q->rl_byte_tokens > (double)bps) {
            q->rl_byte_tokens = (double)bps;
        }
        if (!settle && q->rl_charge_active && refund > 0.0) {
            q->rl_charge_peak_bytes += refund;
            if (q->rl_charge_peak_bytes > (double)bps) {
                q->rl_charge_peak_bytes = (double)bps;
            }
        }
    }
    if (settle) {
        q->rl_charge_active = 0;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

static void ve_tls_key_rate_limit_refund_req(
    ve_tls_producer * producer,
    ve_tls_key_queue * q,
    int64_t now_ms
) {
    if (!producer || !q) {
        return;
    }
    int32_t rps = producer->config.key_rate_limit_rps;
    int32_t bps = producer->config.key_rate_limit_bps;
    producer->config.platform.mutex_lock(producer->mutex);
    if (!q->rl_req_charge_active) {
        producer->config.platform.mutex_unlock(producer->mutex);
        return;
    }
    if (rps <= 0) {
        q->rl_req_charge_active = 0;
        producer->config.platform.mutex_unlock(producer->mutex);
        return;
    }
    if (q->rl_last_ms > 0 && now_ms > q->rl_last_ms) {
        double dt = (double)(now_ms - q->rl_last_ms) / 1000.0;
        q->rl_last_ms = now_ms;
        q->rl_req_tokens += dt * (double)rps;
        if (q->rl_req_tokens > (double)rps) {
            q->rl_req_tokens = (double)rps;
        }
        if (bps > 0) {
            q->rl_byte_tokens += dt * (double)bps;
            if (q->rl_byte_tokens > (double)bps) {
                q->rl_byte_tokens = (double)bps;
            }
        }
    }
    if (q->rl_charge_active && q->rl_byte_tokens > q->rl_charge_peak_bytes) {
        q->rl_charge_peak_bytes = q->rl_byte_tokens;
    }
    if (q->rl_req_tokens > q->rl_charge_peak_reqs) {
        q->rl_charge_peak_reqs = q->rl_req_tokens;
    }
    double max_refund = (double)rps - q->rl_charge_peak_reqs;
    if (max_refund < 0.0) {
        max_refund = 0.0;
    }
    double refund = 1.0;
    if (refund > max_refund) {
        refund = max_refund;
    }
    q->rl_req_tokens += refund;
    if (q->rl_req_tokens > (double)rps) {
        q->rl_req_tokens = (double)rps;
    }
    q->rl_req_charge_active = 0;
    producer->config.platform.mutex_unlock(producer->mutex);
}

static void ve_tls_key_rate_limit_settle_req(
    ve_tls_producer * producer,
    ve_tls_key_queue * q
) {
    if (!producer || !q || !q->rl_req_charge_active) {
        return;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    q->rl_req_charge_active = 0;
    producer->config.platform.mutex_unlock(producer->mutex);
}

static void ve_tls_sender_refund_charged_limits(
    ve_tls_producer * producer,
    ve_tls_key_queue * kq,
    ve_tls_rl_byte_lease * global_lease,
    size_t * charged_key_bytes,
    size_t * charged_global_bytes,
    int * charged_key_req,
    int * charged_global_req
) {
    if (!producer) {
        return;
    }
    if (charged_key_bytes && *charged_key_bytes > 0) {
        int64_t adj_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        ve_tls_key_rate_limit_adjust_bytes(producer, kq, *charged_key_bytes, 0, adj_now, 1);
        *charged_key_bytes = 0;
    } else if (kq && kq->rl_charge_active) {
        ve_tls_key_rate_limit_adjust_bytes(producer, kq, 0, 0, 0, 1);
    }
    if (charged_key_req && *charged_key_req) {
        int64_t adj_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        ve_tls_key_rate_limit_refund_req(producer, kq, adj_now);
        *charged_key_req = 0;
    } else if (kq && kq->rl_req_charge_active) {
        ve_tls_key_rate_limit_settle_req(producer, kq);
    }
    if (charged_global_bytes && *charged_global_bytes > 0) {
        ve_tls_rate_limit_adjust_bytes(producer, global_lease, *charged_global_bytes, 0, 1);
        *charged_global_bytes = 0;
    } else if (global_lease && (global_lease->base.active || global_lease->extra.active)) {
        ve_tls_rate_limit_adjust_bytes(producer, global_lease, 0, 0, 1);
    }
    if (charged_global_req && *charged_global_req) {
        ve_tls_rate_limit_refund_req(producer, global_lease);
        *charged_global_req = 0;
    } else if (global_lease && global_lease->req.active) {
        ve_tls_rate_limit_settle_req(producer, global_lease);
    }
}

static void ve_tls_sender_settle_charged_limits(
    ve_tls_producer * producer,
    ve_tls_key_queue * kq,
    ve_tls_rl_byte_lease * global_lease,
    size_t * charged_key_bytes,
    size_t * charged_global_bytes,
    int * charged_key_req,
    int * charged_global_req
) {
    if (!producer) {
        return;
    }
    if (kq && kq->rl_charge_active) {
        ve_tls_key_rate_limit_adjust_bytes(producer, kq, 0, 0, 0, 1);
    }
    if (kq && kq->rl_req_charge_active) {
        ve_tls_key_rate_limit_settle_req(producer, kq);
    }
    if (global_lease && (global_lease->base.active || global_lease->extra.active)) {
        ve_tls_rate_limit_adjust_bytes(producer, global_lease, 0, 0, 1);
    }
    if (global_lease && global_lease->req.active) {
        ve_tls_rate_limit_settle_req(producer, global_lease);
    }
    if (charged_key_bytes) {
        *charged_key_bytes = 0;
    }
    if (charged_global_bytes) {
        *charged_global_bytes = 0;
    }
    if (charged_key_req) {
        *charged_key_req = 0;
    }
    if (charged_global_req) {
        *charged_global_req = 0;
    }
}

static int ve_tls_key_breaker_allow(ve_tls_producer * producer, ve_tls_key_queue * q, int64_t now_ms, int64_t * next_ready_ms) {
    if (!producer || !q || producer->config.key_breaker_fail_threshold <= 0) {
        return 1;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    int64_t until = q->breaker_open_until_ms;
    if (until == 0 || now_ms >= until) {
        producer->config.platform.mutex_unlock(producer->mutex);
        return 1;
    }
    if (next_ready_ms) {
        *next_ready_ms = until;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
    return 0;
}

static void ve_tls_key_breaker_on_final_result(ve_tls_producer * producer, ve_tls_key_queue * q, int ok) {
    if (!producer || !q || producer->config.key_breaker_fail_threshold <= 0) {
        return;
    }
    int64_t now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    producer->config.platform.mutex_lock(producer->mutex);
    if (ok) {
        q->breaker_consecutive_failures = 0;
        q->breaker_open_until_ms = 0;
        producer->config.platform.mutex_unlock(producer->mutex);
        return;
    }
    q->breaker_consecutive_failures += 1;
    if (q->breaker_consecutive_failures >= producer->config.key_breaker_fail_threshold) {
        int32_t open_ms = producer->config.key_breaker_open_ms > 0 ? producer->config.key_breaker_open_ms : 30000;
        q->breaker_open_until_ms = now + open_ms;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

static void ve_tls_breaker_release_half_open_guard(ve_tls_producer * producer) {
    if (!producer || producer->config.breaker_fail_threshold <= 0) {
        return;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->breaker_half_open_inflight > 0) {
        producer->breaker_half_open_inflight--;
    }
    producer->config.platform.mutex_unlock(producer->mutex);
}

static int ve_tls_is_retryable_http_default(int32_t code) {
    return code == 429 || code == 500 || code == 502 || code == 503 || code == 504;
}

static int ve_tls_is_retryable_transient_http_error_code(const char * error_code) {
    if (!error_code) {
        return 0;
    }
    return strcmp(error_code, "ClientCanceled") == 0 ||
        strcmp(error_code, "Timeout") == 0 ||
        strcmp(error_code, "RequestTimeout") == 0 ||
        strcmp(error_code, "ConnectionClosed") == 0;
}

static int ve_tls_is_retryable_http(
    const ve_tls_producer * producer,
    int32_t code,
    const char * error_code
) {
    if (ve_tls_is_retryable_http_default(code)) {
        return 1;
    }
    if (!producer || !producer->config.retry_transient_http_errors) {
        return 0;
    }
    if (code == 408 || code == 499) {
        return 1;
    }
    return code == 400 && ve_tls_is_retryable_transient_http_error_code(error_code);
}

static int ve_tls_is_authentication_error_code(const char * error_code) {
    if (!error_code) {
        return 0;
    }
    return strcmp(error_code, "CredentialsRefreshFailed") == 0 ||
        strcmp(error_code, "ExpiredToken") == 0 ||
        strcmp(error_code, "InvalidSecurityToken") == 0 ||
        strcmp(error_code, "AuthFailed") == 0 ||
        strcmp(error_code, "SignatureDoesNotMatch") == 0 ||
        strcmp(error_code, "AccessDenied") == 0;
}

static int ve_tls_is_authentication_failure(const ve_tls_error * error) {
    if (!error) {
        return 0;
    }
    if (error->http_code == 401 || error->http_code == 403) {
        return 1;
    }
    return ve_tls_is_authentication_error_code(error->error_code);
}

static void ve_tls_persistent_on_delivery_failure(
    ve_tls_producer * producer,
    const ve_tls_error * error,
    int32_t log_count,
    size_t log_bytes,
    int64_t start_id,
    int64_t end_id
) {
    if (!producer ||
        producer->config.persistent_auth_failure_policy != VE_TLS_PAUTH_DROP ||
        !ve_tls_is_authentication_failure(error)) {
        return;
    }
    uint64_t dropped_logs = log_count > 0 ? (uint64_t)log_count : 1u;
    ve_tls_metric_inc_u64(&producer->m_logs_dropped_total, dropped_logs);
    ve_tls_metric_inc_u64(&producer->m_bytes_dropped_total, log_bytes);
    ve_tls_metrics_emit(producer, "persistent_auth_failure_drop", start_id, end_id);
    ve_tls_metrics_emit(
        producer,
        "log_dropped",
        dropped_logs > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)dropped_logs,
        log_bytes > (size_t)INT64_MAX ? INT64_MAX : (int64_t)log_bytes);
    ve_tls_persistent_on_final_result(producer, VE_TLS_OK, start_id, end_id);
}

static char * ve_tls_strdup_n(const char * s, size_t n) {
    char * p = (char *)ve_tls_calloc(1, n + 1);
    if (!p) {
        return NULL;
    }
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static char * ve_tls_json_get_string(const unsigned char * json, size_t len, const char * key) {
    if (!json || len == 0 || !key) {
        return NULL;
    }
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen + 2 < len; i++) {
        if (json[i] != '\"' || memcmp(json + i + 1, key, klen) != 0 || json[i + 1 + klen] != '\"') {
            continue;
        }
        size_t j = i + 1 + klen + 1;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) {
            j++;
        }
        if (j >= len || json[j] != ':') {
            continue;
        }
        j++;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) {
            j++;
        }
        if (j >= len || json[j] != '\"') {
            continue;
        }
        j++;
        size_t start = j;
        while (j < len) {
            if (json[j] == '\\') {
                j += 2;
                continue;
            }
            if (json[j] == '\"') {
                break;
            }
            j++;
        }
        if (j >= len) {
            return NULL;
        }
        return ve_tls_strdup_n((const char *)(json + start), j - start);
    }
    return NULL;
}

static int ve_tls_query_value_should_escape(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
        return 0;
    }
    return !(c == '-' || c == '_' || c == '.' || c == '~');
}

static char * ve_tls_query_encode_value(const char * value) {
    value = value ? value : "";
    size_t len = strlen(value);
    size_t escape_count = 0;
    for (size_t i = 0; i < len; i++) {
        if (ve_tls_query_value_should_escape((unsigned char)value[i])) {
            escape_count++;
        }
    }
    if (escape_count > (((size_t)-1 - len - 1) / 2)) {
        return NULL;
    }
    size_t n = len + escape_count * 2 + 1;
    char * out = (char *)ve_tls_malloc(n);
    if (!out) {
        return NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)value[i];
        if (ve_tls_query_value_should_escape(c)) {
            out[j++] = '%';
            out[j++] = "0123456789ABCDEF"[c >> 4];
            out[j++] = "0123456789ABCDEF"[c & 0x0F];
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = 0;
    return out;
}

static char * ve_tls_build_put_logs_url(const char * endpoint, const char * encoded_topic_id) {
    endpoint = endpoint ? endpoint : "";
    encoded_topic_id = encoded_topic_id ? encoded_topic_id : "";
    size_t epn = strlen(endpoint);
    size_t tpn = strlen(encoded_topic_id);
    size_t mid = strlen("/PutLogs?TopicId=");
    size_t n = epn;
    if (n > (size_t)-1 - mid) return NULL;
    n += mid;
    if (n > (size_t)-1 - tpn) return NULL;
    n += tpn;
    if (n > (size_t)-1 - 1) return NULL;
    n += 1;
    char * url = (char *)ve_tls_calloc(1, n);
    if (!url) {
        return NULL;
    }
    snprintf(url, n, "%s/PutLogs?TopicId=%s", endpoint, encoded_topic_id);
    return url;
}

static char * ve_tls_extract_host(const char * endpoint) {
    if (!endpoint) {
        return ve_tls_strdup("");
    }
    const char * p = strstr(endpoint, "://");
    p = p ? (p + 3) : endpoint;
    const char * end = strchr(p, '/');
    if (!end) {
        end = p + strlen(p);
    }
    size_t n = (size_t)(end - p);
    return ve_tls_strdup_n(p, n);
}

static void ve_tls_header_buf_release(ve_tls_producer * producer, char * buf, int pooled) {
    size_t clear_size;
    if (!buf) {
        return;
    }
    clear_size = pooled && producer && producer->header_buf_pool.obj_size > 0
        ? producer->header_buf_pool.obj_size
        : strlen(buf);
    ve_tls_secure_zero(buf, clear_size);
    if (pooled && producer && producer->header_buf_pool.obj_size > 0) {
        ve_tls_obj_pool_put(&producer->header_buf_pool, buf);
        return;
    }
    ve_tls_free(buf);
}

static int ve_tls_headers_grow(ve_tls_producer * producer, char ** headers, size_t len, size_t * cap, size_t required, int * pooled) {
    if (!headers || !cap || !pooled) {
        return -1;
    }
    size_t next = *cap ? *cap : 256;
    while (next < required) {
        if (next > (size_t)-1 / 2) {
            next = required;
            break;
        }
        next *= 2;
    }
    if (*pooled) {
        char * p = (char *)ve_tls_malloc(next);
        if (!p) {
            return -1;
        }
        if (*headers && len > 0) {
            memcpy(p, *headers, len);
        }
        p[len] = 0;
        ve_tls_header_buf_release(producer, *headers, 1);
        *headers = p;
        *cap = next;
        *pooled = 0;
        return 0;
    }
    char * p = (char *)ve_tls_realloc(*headers, next);
    if (!p) {
        return -1;
    }
    *headers = p;
    *cap = next;
    return 0;
}

static void ve_tls_headers_try_use_pool(ve_tls_producer * producer, char ** headers, size_t len, size_t * cap, int * pooled) {
    if (!producer || !headers || !*headers || !cap || !pooled || *pooled) {
        return;
    }
    size_t pool_cap = producer->header_buf_pool.obj_size;
    if (pool_cap == 0 || len + 1 > pool_cap) {
        return;
    }
    char * pooled_buf = (char *)ve_tls_obj_pool_get(&producer->header_buf_pool);
    if (!pooled_buf) {
        return;
    }
    memcpy(pooled_buf, *headers, len);
    pooled_buf[len] = 0;
    ve_tls_free(*headers);
    *headers = pooled_buf;
    *cap = pool_cap;
    *pooled = 1;
}

static int ve_tls_headers_append(ve_tls_producer * producer, char ** headers, size_t * len, size_t * cap, int * pooled, const char * k, const char * v) {
    if (!headers || !len || !cap || !pooled || !k || !v) {
        return -1;
    }
    size_t kn = strlen(k);
    size_t vn = strlen(v);
    size_t need = kn;
    if (need > (size_t)-1 - 2) return -1;
    need += 2;
    if (need > (size_t)-1 - vn) return -1;
    need += vn;
    if (need > (size_t)-1 - 1) return -1;
    need += 1;
    size_t required = *len;
    if (required > (size_t)-1 - need) return -1;
    required += need;
    if (required > (size_t)-1 - 1) return -1;
    required += 1;
    if (required > *cap) {
        if (ve_tls_headers_grow(producer, headers, *len, cap, required, pooled) != 0) {
            return -1;
        }
    }
    int written = snprintf(*headers + *len, *cap - *len, "%s: %s\n", k, v);
    if (written <= 0) {
        return -1;
    }
    *len += (size_t)written;
    return 0;
}

static char * ve_tls_dup_body_limited(const unsigned char * data, size_t size) {
    if (!data || size == 0) {
        return NULL;
    }
    size_t n = size;
    if (n > 2048) {
        n = 2048;
    }
    return ve_tls_strdup_n((const char *)data, n);
}

static void ve_tls_error_set_client(ve_tls_error * out, const char * msg) {
    if (!out) {
        return;
    }
    out->http_code = -1;
    out->transport_kind = VE_TLS_TRANSPORT_GENERIC;
    out->transport_code = 0;
    out->retryable = 0;
    out->error_code = ve_tls_strdup("ClientError");
    out->error_message = msg ? ve_tls_strdup(msg) : NULL;
}

static void ve_tls_error_set_http(
    const ve_tls_producer * producer,
    ve_tls_error * out,
    int32_t http_code
) {
    if (!out) {
        return;
    }
    out->http_code = http_code;
    out->retryable = ve_tls_is_retryable_http(producer, http_code, NULL) ? 1 : 0;
}

static void ve_tls_error_parse_body_fields(ve_tls_error * out, const unsigned char * body, size_t body_size) {
    if (!out || !body || body_size == 0) {
        return;
    }
    if (!out->error_code) {
        out->error_code = ve_tls_json_get_string(body, body_size, "errorCode");
        if (!out->error_code) {
            out->error_code = ve_tls_json_get_string(body, body_size, "ErrorCode");
        }
    }
    if (!out->error_message) {
        out->error_message = ve_tls_json_get_string(body, body_size, "errorMessage");
        if (!out->error_message) {
            out->error_message = ve_tls_json_get_string(body, body_size, "ErrorMessage");
        }
    }
    if (!out->request_id) {
        out->request_id = ve_tls_json_get_string(body, body_size, "requestID");
        if (!out->request_id) {
            out->request_id = ve_tls_json_get_string(body, body_size, "requestId");
        }
        if (!out->request_id) {
            out->request_id = ve_tls_json_get_string(body, body_size, "RequestId");
        }
    }
}

static char * ve_tls_error_build_message(const ve_tls_error * e) {
    if (!e) {
        return NULL;
    }
    if (e->http_code == 200) {
        return NULL;
    }
    if (e->http_code > 0) {
        if (e->error_code && e->error_message) {
            char code_s[32];
            snprintf(code_s, sizeof(code_s), "%d", e->http_code);
            size_t n = strlen("HTTP ") + strlen(code_s) + 1 + strlen(e->error_code) + 2 + strlen(e->error_message) + 1;
            char * out = (char *)ve_tls_calloc(1, n);
            if (!out) {
                return NULL;
            }
            snprintf(out, n, "HTTP %s %s: %s", code_s, e->error_code, e->error_message);
            return out;
        }
        if (e->error_message) {
            return ve_tls_strdup(e->error_message);
        }
        return ve_tls_strdup("non-200 response");
    }
    if (e->error_message) {
        return ve_tls_strdup(e->error_message);
    }
    return ve_tls_strdup("client error");
}

typedef struct {
    char * access_key_id;
    char * access_key_secret;
    char * security_token;
    char * api_key;
} ve_tls_owned_credentials;

typedef struct {
    ve_tls_producer * producer;
    int64_t version;
    char * access_key_id;
    char * access_key_secret;
    char * security_token;
} ve_tls_static_cred_cache;

static __thread ve_tls_static_cred_cache g_static_cred_cache;

static void ve_tls_owned_credentials_free(ve_tls_owned_credentials * owned) {
    if (!owned) {
        return;
    }
    ve_tls_secure_free_str(&owned->access_key_id);
    ve_tls_secure_free_str(&owned->access_key_secret);
    ve_tls_secure_free_str(&owned->security_token);
    ve_tls_secure_free_str(&owned->api_key);
    memset(owned, 0, sizeof(*owned));
}

static void ve_tls_static_cred_cache_free(ve_tls_static_cred_cache * cache) {
    if (!cache) {
        return;
    }
    ve_tls_secure_free_str(&cache->access_key_id);
    ve_tls_secure_free_str(&cache->access_key_secret);
    ve_tls_secure_free_str(&cache->security_token);
    memset(cache, 0, sizeof(*cache));
}

static const ve_tls_runtime_snapshot * ve_tls_snapshot_acquire_static_cred(ve_tls_producer * producer, int64_t * out_version) {
    if (!producer || !out_version) {
        return NULL;
    }
    for (int i = 0; i < 4; i++) {
        int64_t want_version = __atomic_load_n(&producer->static_cred_version, __ATOMIC_ACQUIRE);
        const ve_tls_runtime_snapshot * snapshot = ve_tls_runtime_snapshot_acquire(producer);
        if (!snapshot) {
            return NULL;
        }
        if (snapshot->static_cred_version == want_version) {
            *out_version = want_version;
            return snapshot;
        }
        ve_tls_runtime_snapshot_release(snapshot);
    }
    return NULL;
}

static int ve_tls_static_cred_cache_refresh(ve_tls_producer * producer, ve_tls_static_cred_cache * cache) {
    if (!producer || !cache) {
        return -1;
    }
    char * ak = NULL;
    char * sk = NULL;
    char * tok = NULL;
    int64_t version = 0;
    int token_required = 0;
    const ve_tls_runtime_snapshot * snapshot = ve_tls_snapshot_acquire_static_cred(producer, &version);
    if (!snapshot) {
        return -2;
    }
    ak = snapshot->access_key_id ? ve_tls_strdup(snapshot->access_key_id) : NULL;
    sk = snapshot->access_key_secret ? ve_tls_strdup(snapshot->access_key_secret) : NULL;
    tok = snapshot->security_token ? ve_tls_strdup(snapshot->security_token) : NULL;
    token_required = snapshot->security_token != NULL;
    ve_tls_runtime_snapshot_release(snapshot);
    if (!ak || !sk || (token_required && !tok)) {
        ve_tls_secure_free_str(&ak);
        ve_tls_secure_free_str(&sk);
        ve_tls_secure_free_str(&tok);
        return -1;
    }
    ve_tls_static_cred_cache_free(cache);
    cache->producer = producer;
    cache->version = version;
    cache->access_key_id = ak;
    cache->access_key_secret = sk;
    cache->security_token = tok;
    return 0;
}

static int ve_tls_get_dynamic_credentials_owned(
    ve_tls_producer * producer,
    int64_t now_ms,
    const char ** out_ak,
    const char ** out_sk,
    const char ** out_token,
    ve_tls_owned_credentials * owned) {
    if (!producer || !out_ak || !out_sk || !out_token || !owned) {
        return -1;
    }
    int64_t advance = producer->config.credentials_expire_advance_ms;
    if (advance < 0) {
        advance = 0;
    }
    int64_t min_int = producer->config.credentials_refresh_min_interval_ms;
    if (min_int < 0) {
        min_int = 0;
    }

    for (;;) {
        producer->config.platform.mutex_lock(producer->mutex);
        while (producer->cred_refreshing) {
            producer->config.platform.cond_wait(producer->send_cond, producer->mutex);
        }

        int have = producer->cred_access_key_id && producer->cred_access_key_secret;
        int need = 0;
        if (!have) {
            need = 1;
        } else if (producer->cred_expire_ms > 0 && now_ms + advance >= producer->cred_expire_ms) {
            need = 1;
        }

        if (!need) {
            int token_required = producer->cred_security_token != NULL;
            owned->access_key_id = producer->cred_access_key_id ? ve_tls_strdup(producer->cred_access_key_id) : NULL;
            owned->access_key_secret = producer->cred_access_key_secret ? ve_tls_strdup(producer->cred_access_key_secret) : NULL;
            owned->security_token = producer->cred_security_token ? ve_tls_strdup(producer->cred_security_token) : NULL;
            producer->config.platform.mutex_unlock(producer->mutex);
            if (!owned->access_key_id || !owned->access_key_secret ||
                (token_required && !owned->security_token)) {
                ve_tls_owned_credentials_free(owned);
                return -1;
            }
            *out_ak = owned->access_key_id;
            *out_sk = owned->access_key_secret;
            *out_token = owned->security_token;
            return 0;
        }

        if (min_int > 0 && producer->cred_last_refresh_ms > 0 && now_ms - producer->cred_last_refresh_ms < min_int) {
            if (have) {
                int token_required = producer->cred_security_token != NULL;
                owned->access_key_id = producer->cred_access_key_id ? ve_tls_strdup(producer->cred_access_key_id) : NULL;
                owned->access_key_secret = producer->cred_access_key_secret ? ve_tls_strdup(producer->cred_access_key_secret) : NULL;
                owned->security_token = producer->cred_security_token ? ve_tls_strdup(producer->cred_security_token) : NULL;
                producer->config.platform.mutex_unlock(producer->mutex);
                if (!owned->access_key_id || !owned->access_key_secret ||
                    (token_required && !owned->security_token)) {
                    ve_tls_owned_credentials_free(owned);
                    return -1;
                }
                *out_ak = owned->access_key_id;
                *out_sk = owned->access_key_secret;
                *out_token = owned->security_token;
                return 0;
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            return -1;
        }

        producer->cred_refreshing = 1;
        producer->config.platform.mutex_unlock(producer->mutex);

        ve_tls_credentials creds;
        memset(&creds, 0, sizeof(creds));
        ve_tls_metrics_emit(producer, "credentials_refresh_attempt", 1, 0);
        int prc = producer->config.credentials_provider(&creds, producer->config.credentials_provider_param);

        producer->config.platform.mutex_lock(producer->mutex);
        producer->cred_last_refresh_ms = now_ms;
        if (prc == 0 && creds.access_key_id && creds.access_key_secret) {
            int token_required = creds.security_token && creds.security_token[0] != 0;
            ve_tls_secure_free_str(&producer->cred_access_key_id);
            ve_tls_secure_free_str(&producer->cred_access_key_secret);
            ve_tls_secure_free_str(&producer->cred_security_token);
            producer->cred_access_key_id = ve_tls_strdup(creds.access_key_id);
            producer->cred_access_key_secret = ve_tls_strdup(creds.access_key_secret);
            producer->cred_security_token = token_required ? ve_tls_strdup(creds.security_token) : NULL;
            producer->cred_expire_ms = creds.expire_time_ms;
            if (!producer->cred_access_key_id || !producer->cred_access_key_secret ||
                (token_required && !producer->cred_security_token)) {
                ve_tls_secure_free_str(&producer->cred_access_key_id);
                ve_tls_secure_free_str(&producer->cred_access_key_secret);
                ve_tls_secure_free_str(&producer->cred_security_token);
                producer->cred_access_key_id = NULL;
                producer->cred_access_key_secret = NULL;
                producer->cred_security_token = NULL;
                producer->cred_expire_ms = 0;
                prc = -1;
            }
        } else {
            prc = -1;
        }
        producer->cred_refreshing = 0;
        producer->config.platform.cond_broadcast(producer->send_cond);
        producer->config.platform.mutex_unlock(producer->mutex);

        if (prc != 0) {
            ve_tls_metrics_emit(producer, "credentials_refresh_failed", 1, 0);
            return -1;
        }
        ve_tls_metrics_emit(producer, "credentials_refresh_ok", 1, 0);
    }
}

static int ve_tls_get_signing_credentials(
    ve_tls_producer * producer,
    int64_t now_ms,
    const char ** out_ak,
    const char ** out_sk,
    const char ** out_token,
    ve_tls_owned_credentials * owned,
    int64_t * out_static_cred_version) {
    if (!producer || !out_ak || !out_sk || !out_token || !owned ||
        !out_static_cred_version) {
        return -1;
    }
    *out_ak = NULL;
    *out_sk = NULL;
    *out_token = NULL;
    *out_static_cred_version = 0;
    memset(owned, 0, sizeof(*owned));

    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->cfg_api_key && producer->cfg_api_key[0] != 0) {
        owned->api_key = ve_tls_strdup(producer->cfg_api_key);
        *out_static_cred_version = __atomic_load_n(&producer->static_cred_version, __ATOMIC_ACQUIRE);
        producer->config.platform.mutex_unlock(producer->mutex);
        if (!owned->api_key) {
            ve_tls_owned_credentials_free(owned);
            return -1;
        }
        return 0;
    }
    producer->config.platform.mutex_unlock(producer->mutex);

    if (!producer->config.credentials_provider) {
        int64_t version = __atomic_load_n(&producer->static_cred_version, __ATOMIC_ACQUIRE);
        *out_static_cred_version = version;
        if (g_static_cred_cache.producer != producer || g_static_cred_cache.version != version) {
            if (ve_tls_static_cred_cache_refresh(producer, &g_static_cred_cache) != 0) {
                return -1;
            }
        }
        if (!g_static_cred_cache.access_key_id || !g_static_cred_cache.access_key_secret) {
            return -1;
        }
        *out_ak = g_static_cred_cache.access_key_id;
        *out_sk = g_static_cred_cache.access_key_secret;
        *out_token = g_static_cred_cache.security_token;
        *out_static_cred_version = g_static_cred_cache.version;
        return 0;
    }

    return ve_tls_get_dynamic_credentials_owned(producer, now_ms, out_ak, out_sk, out_token, owned);
}

static int ve_tls_is_sensitive_header_key(const char * key, size_t n) {
    if (!key || n == 0) return 0;
    if (n == strlen("authorization") && strncasecmp(key, "authorization", n) == 0) return 1;
    if (n == strlen("x-security-token") && strncasecmp(key, "x-security-token", n) == 0) return 1;
    if (n == strlen("x-date") && strncasecmp(key, "x-date", n) == 0) return 1;
    if (n == strlen("x-content-sha256") && strncasecmp(key, "x-content-sha256", n) == 0) return 1;
    if (n == strlen("x-tls-anonymous-identity") && strncasecmp(key, "x-tls-anonymous-identity", n) == 0) return 1;
    return 0;
}

static void ve_tls_http_debug_log_request(const ve_tls_http_request * req) {
    if (!req || req->debug_log == 0) return;
    fprintf(stderr,
        "http_debug request method=%s url=%s connect_timeout_ms=%lld timeout_ms=%lld tls_verify_peer=%d tls_verify_host=%d user_agent_set=%d proxy_set=%d\n",
        req->method ? req->method : "",
        req->url ? req->url : "",
        (long long)req->connect_timeout_ms,
        (long long)req->timeout_ms,
        (int)req->tls_verify_peer,
        (int)req->tls_verify_host,
        (req->user_agent && req->user_agent[0] != 0) ? 1 : 0,
        (req->proxy && req->proxy[0] != 0) ? 1 : 0
    );
    int has_rawsize = 0, has_comp = 0, has_count = 0, has_earliest = 0, has_latest = 0, has_apiver = 0;
    if (req->headers && req->headers[0] != 0) {
        const char * p = req->headers;
        const char * line = p;
        while (*p) {
            if (*p == '\n') {
                const char * end = p;
                const char * colon = memchr(line, ':', (size_t)(end - line));
                if (colon) {
                    const char * key = line;
                    size_t kn = (size_t)(colon - key);
                    while (kn > 0 && (key[kn - 1] == ' ' || key[kn - 1] == '\t')) kn--;
                    if (!ve_tls_is_sensitive_header_key(key, kn)) {
                        if (kn == strlen("x-tls-bodyrawsize") && strncasecmp(key, "x-tls-bodyrawsize", kn) == 0) has_rawsize = 1;
                        else if (kn == strlen("x-tls-compresstype") && strncasecmp(key, "x-tls-compresstype", kn) == 0) has_comp = 1;
                        else if (kn == strlen("log-count") && strncasecmp(key, "log-count", kn) == 0) has_count = 1;
                        else if (kn == strlen("earliest-log-time") && strncasecmp(key, "earliest-log-time", kn) == 0) has_earliest = 1;
                        else if (kn == strlen("latest-log-time") && strncasecmp(key, "latest-log-time", kn) == 0) has_latest = 1;
                        else if (kn == strlen("x-tls-apiversion") && strncasecmp(key, "x-tls-apiversion", kn) == 0) has_apiver = 1;
                    }
                }
                line = p + 1;
            }
            p++;
        }
    }
    fprintf(stderr,
        "http_debug io_headers apiversion=%d bodyrawsize=%d compresstype=%d log_count=%d earliest=%d latest=%d\n",
        has_apiver, has_rawsize, has_comp, has_count, has_earliest, has_latest
    );
}

static void ve_tls_http_debug_log_failure(const ve_tls_http_request * req, const ve_tls_http_response * resp) {
    if (!req || req->debug_log == 0 || !resp) return;
    fprintf(stderr,
        "http_debug failure http_code=%d transport_kind=%d transport_code=%d transport_retryable=%d req_id=%s error_code=%s\n",
        (int)resp->status_code,
        (int)resp->transport_kind,
        (int)resp->transport_code,
        (int)resp->transport_retryable,
        resp->request_id ? resp->request_id : "",
        resp->error_code ? resp->error_code : ""
    );
}

typedef struct {
    ve_tls_producer * producer;
    int64_t version;
    char * endpoint;
    char * topic_id;
    char * region;
    char * api_version;
    char * compress_type;
    char * default_hash_key;
    char * ca_cert_path;
    char * proxy;
    char * user_agent;
    char * url;
    char * host;
    char * query;
    int32_t connect_timeout_ms;
    int32_t request_timeout_ms;
    int32_t tls_verify_peer;
    int32_t tls_verify_host;
    int32_t http_debug;
    int32_t tcp_keepalive;
    int32_t tcp_keepidle;
    int32_t tcp_keepintvl;
} ve_tls_send_cfg_cache;

static __thread ve_tls_send_cfg_cache g_send_cfg_cache;

static void ve_tls_send_cfg_cache_free(ve_tls_send_cfg_cache * s) {
    if (!s) {
        return;
    }
    ve_tls_free(s->endpoint);
    ve_tls_free(s->topic_id);
    ve_tls_free(s->region);
    ve_tls_free(s->api_version);
    ve_tls_free(s->compress_type);
    ve_tls_free(s->default_hash_key);
    ve_tls_free(s->ca_cert_path);
    ve_tls_free(s->proxy);
    ve_tls_free(s->user_agent);
    ve_tls_free(s->url);
    ve_tls_free(s->host);
    ve_tls_free(s->query);
    memset(s, 0, sizeof(*s));
}

static void ve_tls_sender_thread_cache_clear(void) {
    ve_tls_send_cfg_cache_free(&g_send_cfg_cache);
    ve_tls_static_cred_cache_free(&g_static_cred_cache);
    ve_tls_sign_thread_cache_clear();
}

static char * ve_tls_build_topic_query(const char * encoded_topic_id) {
    if (!encoded_topic_id || encoded_topic_id[0] == 0) {
        return ve_tls_strdup("");
    }
    size_t qn = strlen("TopicId=");
    size_t tpn = strlen(encoded_topic_id);
    if (qn > (size_t)-1 - tpn) {
        return NULL;
    }
    qn += tpn;
    if (qn > (size_t)-1 - 1) {
        return NULL;
    }
    qn += 1;
    char * query = (char *)ve_tls_calloc(1, qn);
    if (!query) {
        return NULL;
    }
    snprintf(query, qn, "TopicId=%s", encoded_topic_id);
    return query;
}

static const ve_tls_runtime_snapshot * ve_tls_snapshot_acquire_send_cfg(ve_tls_producer * producer, int64_t * out_version) {
    if (!producer || !out_version) {
        return NULL;
    }
    for (int i = 0; i < 4; i++) {
        int64_t want_version = __atomic_load_n(&producer->send_cfg_version, __ATOMIC_ACQUIRE);
        const ve_tls_runtime_snapshot * snapshot = ve_tls_runtime_snapshot_acquire(producer);
        if (!snapshot) {
            return NULL;
        }
        if (snapshot->send_cfg_version == want_version) {
            *out_version = want_version;
            return snapshot;
        }
        ve_tls_runtime_snapshot_release(snapshot);
    }
    return NULL;
}

static int ve_tls_send_cfg_cache_refresh(ve_tls_producer * producer, ve_tls_send_cfg_cache * out) {
    if (!producer || !out) {
        return -1;
    }
    ve_tls_send_cfg_cache next;
    memset(&next, 0, sizeof(next));
    const ve_tls_runtime_snapshot * snapshot = ve_tls_snapshot_acquire_send_cfg(producer, &next.version);
    if (!snapshot) {
        return -3;
    }
    next.endpoint = snapshot->endpoint ? ve_tls_strdup(snapshot->endpoint) : ve_tls_strdup("");
    next.topic_id = snapshot->topic_id ? ve_tls_strdup(snapshot->topic_id) : ve_tls_strdup("");
    next.region = snapshot->region ? ve_tls_strdup(snapshot->region) : ve_tls_strdup("");
    next.api_version = snapshot->api_version ? ve_tls_strdup(snapshot->api_version) : ve_tls_strdup(VE_TLS_C_SDK_API_VERSION);
    next.compress_type = snapshot->compress_type ? ve_tls_strdup(snapshot->compress_type) : ve_tls_strdup("none");
    next.default_hash_key = snapshot->default_hash_key ? ve_tls_strdup(snapshot->default_hash_key) : NULL;
    next.ca_cert_path = snapshot->ca_cert_path ? ve_tls_strdup(snapshot->ca_cert_path) : NULL;
    next.proxy = snapshot->proxy ? ve_tls_strdup(snapshot->proxy) : NULL;
    next.user_agent = snapshot->user_agent ? ve_tls_strdup(snapshot->user_agent) : NULL;
    next.connect_timeout_ms = snapshot->connect_timeout_ms;
    next.request_timeout_ms = snapshot->request_timeout_ms;
    next.tls_verify_peer = snapshot->tls_verify_peer;
    next.tls_verify_host = snapshot->tls_verify_host;
    next.http_debug = snapshot->http_debug;
    next.tcp_keepalive = snapshot->tcp_keepalive;
    next.tcp_keepidle = snapshot->tcp_keepidle;
    next.tcp_keepintvl = snapshot->tcp_keepintvl;
    ve_tls_runtime_snapshot_release(snapshot);

    if (!next.endpoint || !next.topic_id || !next.region || !next.api_version || !next.compress_type) {
        ve_tls_send_cfg_cache_free(&next);
        return -1;
    }
    char * encoded_topic_id = ve_tls_query_encode_value(next.topic_id);
    if (!encoded_topic_id) {
        ve_tls_send_cfg_cache_free(&next);
        return -2;
    }
    next.url = ve_tls_build_put_logs_url(next.endpoint, encoded_topic_id);
    next.host = ve_tls_extract_host(next.endpoint);
    next.query = ve_tls_build_topic_query(encoded_topic_id);
    ve_tls_free(encoded_topic_id);
    if (!next.url || !next.host || !next.query) {
        ve_tls_send_cfg_cache_free(&next);
        return -2;
    }
    next.producer = producer;
    ve_tls_send_cfg_cache_free(out);
    *out = next;
    return 0;
}

typedef struct {
    ve_tls_send_done_fn cb;
    void * cb_param;
    ve_tls_send_done_v2_fn cb2;
    void * cb2_param;
} ve_tls_send_callbacks;

static ve_tls_send_callbacks ve_tls_capture_callbacks(ve_tls_producer * producer) {
    ve_tls_send_callbacks out;
    memset(&out, 0, sizeof(out));
    if (!producer) {
        return out;
    }
    out.cb = __atomic_load_n(&producer->send_done, __ATOMIC_ACQUIRE);
    out.cb_param = __atomic_load_n(&producer->send_done_param, __ATOMIC_ACQUIRE);
    out.cb2 = __atomic_load_n(&producer->send_done_v2, __ATOMIC_ACQUIRE);
    out.cb2_param = __atomic_load_n(&producer->send_done_v2_param, __ATOMIC_ACQUIRE);
    return out;
}

void ve_tls_diagnostic_emit(
    ve_tls_producer * producer,
    const ve_tls_delivery_diagnostic * diagnostic
) {
    if (!producer || !diagnostic) {
        return;
    }
    ve_tls_delivery_diagnostic_fn callback = producer->delivery_diagnostic;
    if (callback) {
        callback(diagnostic, producer->delivery_diagnostic_param);
    }
}

static void ve_tls_sender_emit_diagnostic(
    ve_tls_producer * producer,
    ve_tls_delivery_diagnostic_event_type event_type,
    ve_tls_delivery_diagnostic_reason reason,
    const ve_tls_send_task * task,
    const ve_tls_error * error,
    size_t raw_bytes,
    size_t compressed_bytes,
    int64_t elapsed_ms,
    int64_t delay_ms
) {
    if (!producer || !task) {
        return;
    }
    ve_tls_delivery_diagnostic_fn callback = producer->delivery_diagnostic;
    void * callback_param = producer->delivery_diagnostic_param;
    if (!callback) {
        return;
    }
    if (elapsed_ms < 0) {
        int64_t now_ms = producer->config.platform.time_ms
            ? producer->config.platform.time_ms()
            : task->delivery_start_ms;
        elapsed_ms = task->delivery_started && now_ms >= task->delivery_start_ms
            ? now_ms - task->delivery_start_ms
            : 0;
    }
    ve_tls_delivery_diagnostic diagnostic;
    memset(&diagnostic, 0, sizeof(diagnostic));
    diagnostic.event = event_type;
    diagnostic.reason = reason;
    diagnostic.start_id = task->start_id;
    diagnostic.end_id = task->end_id;
    diagnostic.attempt_count = task->delivery_attempt_count;
    diagnostic.cycle_attempt_count = task->delivery_cycle_attempt_count;
    diagnostic.elapsed_ms = elapsed_ms;
    diagnostic.delay_ms = delay_ms;
    diagnostic.log_count = task->log_count;
    int rewrite_active = producer->config.rewrite_log_time_on_send && !task->is_raw;
    diagnostic.raw_bytes = raw_bytes > 0 ? raw_bytes : task->raw_body_size;
    diagnostic.compressed_bytes = compressed_bytes > 0
        ? compressed_bytes
        : (rewrite_active ? 0 : task->body_size);
    diagnostic.attempt_id = task->diagnostic_attempt_id;
    diagnostic.attempt_elapsed_ms = -1;
    diagnostic.queue_wait_ms = task->diagnostic_queue_wait_ms;
    if (diagnostic.attempt_id == 0 && diagnostic.queue_wait_ms == 0) {
        diagnostic.queue_wait_ms = -1;
    }
    diagnostic.disposition = VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_UNKNOWN;
    diagnostic.metadata_version = VE_TLS_DELIVERY_DIAGNOSTIC_METADATA_VERSION_1;
    diagnostic.metadata_size = (uint32_t)sizeof(diagnostic);
    if (task->diagnostic_attempt_id > 0 && task->diagnostic_attempt_elapsed_ms >= 0) {
        diagnostic.attempt_elapsed_ms = task->diagnostic_attempt_elapsed_ms;
    }
    if (event_type == VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_RETAINED) {
        diagnostic.disposition = producer->persistent
            ? VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_RETAINED_WAL
            : VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_RETAINED_MEMORY;
    } else if (event_type == VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL) {
        if (reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS) {
            diagnostic.disposition = VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_SUCCESS;
        } else if (producer->persistent && task->integrity_failed) {
            diagnostic.disposition = VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_RETAINED_WAL;
        } else if (!producer->persistent) {
            /* This path releases a memory-only task after the callback. */
            diagnostic.disposition = VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_DISCARD;
        }
    }
    if (error) {
        diagnostic.http_code = error->http_code;
        diagnostic.transport_code = error->transport_code;
        diagnostic.retryable = error->retryable;
        diagnostic.request_id = error->request_id;
        diagnostic.error_code = error->error_code;
    }
    (void)callback_param;
    ve_tls_diagnostic_emit(producer, &diagnostic);
}

static void ve_tls_sender_set_synthetic_error(
    ve_tls_error * error,
    const char * error_code,
    const char * error_message,
    int32_t retryable
) {
    if (!error) {
        return;
    }
    ve_tls_error_free_fields(error);
    memset(error, 0, sizeof(*error));
    error->http_code = -1;
    error->transport_kind = VE_TLS_TRANSPORT_GENERIC;
    error->transport_code = 0;
    error->retryable = retryable;
    error->error_code = error_code ? ve_tls_strdup(error_code) : NULL;
    error->error_message = error_message ? ve_tls_strdup(error_message) : NULL;
}

enum {
    VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET = -3,
    VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED = -4
};

static int64_t ve_tls_sender_deadline_from_duration(
    int64_t start_ms,
    int64_t duration_ms
) {
    if (duration_ms <= 0) {
        return 0;
    }
    if (start_ms > INT64_MAX - duration_ms) {
        return INT64_MAX;
    }
    return start_ms + duration_ms;
}

static int64_t ve_tls_sender_deadline_remaining(
    int64_t deadline_ms,
    int64_t now_ms
) {
    if (deadline_ms <= 0 || now_ms >= deadline_ms) {
        return 0;
    }
    if (now_ms < 0 && deadline_ms > INT64_MAX + now_ms) {
        return INT64_MAX;
    }
    return deadline_ms - now_ms;
}

static int64_t ve_tls_sender_nonneg_diff(
    int64_t later_ms,
    int64_t earlier_ms
) {
    if (later_ms <= earlier_ms) {
        return 0;
    }
    if (earlier_ms < 0 && later_ms > INT64_MAX + earlier_ms) {
        return INT64_MAX;
    }
    return later_ms - earlier_ms;
}

static void ve_tls_sender_clear_diagnostic_attempt(
    ve_tls_producer * producer,
    ve_tls_send_task * task
) {
    if (producer && producer->delivery_diagnostic && task) {
        task->diagnostic_attempt_id = 0;
        task->diagnostic_attempt_monotonic_ms = -1;
        task->diagnostic_attempt_elapsed_ms = -1;
        task->diagnostic_queue_wait_ms = -1;
    }
}

/* Compute, advertise, and sleep the bounded intra-cycle retry backoff after
 * ATTEMPT_FINISHED and retry metrics have already run.
 *
 * Returns 0 if the sender should continue to the next attempt, or 1 if the
 * memory retention or retry budget deadline expired before sleeping (in which
 * case *out_terminal_reason, diagnostic attempt context, and *err are updated
 * to match the top-of-loop local cutoff contract). */
static int ve_tls_sender_wait_retry_backoff(
    ve_tls_producer * producer,
    ve_tls_send_task * task,
    ve_tls_error * err,
    int32_t attempt,
    int64_t start_time,
    int64_t now2,
    int64_t retention_deadline,
    size_t last_raw_body_size,
    size_t last_send_body_size,
    ve_tls_delivery_diagnostic_reason * out_terminal_reason
) {
    int64_t delay = ve_tls_retry_next_interval_ms(&producer->config.retry_policy, attempt);
    if (delay < 0) {
        delay = 0;
    }
    int64_t retry_budget_deadline = (producer->config.retry_policy.total_timeout_ms > 0 && start_time > 0)
        ? ve_tls_sender_deadline_from_duration(
            start_time, producer->config.retry_policy.total_timeout_ms)
        : 0;
    int64_t last_valid_now = now2 > 0 ? now2 : 0;
    if (last_valid_now > 0) {
        if (retry_budget_deadline > 0) {
            int64_t rem_budget = ve_tls_sender_deadline_remaining(retry_budget_deadline, last_valid_now);
            if (delay > rem_budget) {
                delay = rem_budget;
            }
        }
        if (retention_deadline > 0) {
            int64_t rem_ret = ve_tls_sender_deadline_remaining(retention_deadline, last_valid_now);
            if (delay > rem_ret) {
                delay = rem_ret;
            }
        }
    }

    int64_t sched_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : last_valid_now;
    if (sched_now > 0) {
        if (retention_deadline > 0 && sched_now >= retention_deadline) {
            ve_tls_sender_clear_diagnostic_attempt(producer, task);
            ve_tls_sender_set_synthetic_error(
                err, "RetryRetentionExpired", "memory retry retention expired", 0);
            *out_terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            return 1;
        }
        if (retry_budget_deadline > 0 && sched_now >= retry_budget_deadline) {
            ve_tls_sender_clear_diagnostic_attempt(producer, task);
            ve_tls_sender_set_synthetic_error(
                err, "RetryBudgetExceeded", "retry budget exhausted", 1);
            *out_terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
            return 1;
        }
        /* Keep remaining wait monotonically non-increasing using only valid
         * (> 0) clock samples and a high-water valid baseline so transient
         * invalid (<= 0) reads or wall-clock rollbacks never inflate or skip
         * the bounded retry backoff. */
        if (last_valid_now > 0) {
            int64_t cb_elapsed = ve_tls_sender_nonneg_diff(sched_now, last_valid_now);
            delay = cb_elapsed >= delay ? 0 : (delay - cb_elapsed);
        }
        if (retry_budget_deadline > 0) {
            int64_t rem_budget = ve_tls_sender_deadline_remaining(retry_budget_deadline, sched_now);
            if (delay > rem_budget) {
                delay = rem_budget;
            }
        }
        if (retention_deadline > 0) {
            int64_t rem_ret = ve_tls_sender_deadline_remaining(retention_deadline, sched_now);
            if (delay > rem_ret) {
                delay = rem_ret;
            }
        }
        if (sched_now > last_valid_now) {
            last_valid_now = sched_now;
        }
    }

    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_RETRY_SCHEDULED,
        VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
        task,
        err,
        last_raw_body_size,
        last_send_body_size,
        -1,
        delay);

    int64_t sleep_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : last_valid_now;
    int64_t sleep_delay = delay;
    if (sleep_now > 0) {
        if (retention_deadline > 0 && sleep_now >= retention_deadline) {
            ve_tls_sender_clear_diagnostic_attempt(producer, task);
            ve_tls_sender_set_synthetic_error(
                err, "RetryRetentionExpired", "memory retry retention expired", 0);
            *out_terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            return 1;
        }
        if (retry_budget_deadline > 0 && sleep_now >= retry_budget_deadline) {
            ve_tls_sender_clear_diagnostic_attempt(producer, task);
            ve_tls_sender_set_synthetic_error(
                err, "RetryBudgetExceeded", "retry budget exhausted", 1);
            *out_terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
            return 1;
        }
        if (last_valid_now > 0) {
            int64_t sched_cb_elapsed = ve_tls_sender_nonneg_diff(sleep_now, last_valid_now);
            sleep_delay = sched_cb_elapsed >= sleep_delay ? 0 : (sleep_delay - sched_cb_elapsed);
        }
        if (retry_budget_deadline > 0) {
            int64_t rem_budget = ve_tls_sender_deadline_remaining(retry_budget_deadline, sleep_now);
            if (sleep_delay > rem_budget) {
                sleep_delay = rem_budget;
            }
        }
        if (retention_deadline > 0) {
            int64_t rem_ret = ve_tls_sender_deadline_remaining(retention_deadline, sleep_now);
            if (sleep_delay > rem_ret) {
                sleep_delay = rem_ret;
            }
        }
    }
    if (sleep_delay > 0) {
        producer->config.platform.sleep_ms(sleep_delay);
    }
    return 0;
}

/* The popped task stays owned by the sender until push_front succeeds. A
 * concurrent enqueue can fill its former slot and force a failing allocation.
 * Persistent tasks remain unacknowledged for recovery; memory-only tasks get
 * one explicit terminal failure. Neither failure path allocates memory. */
static void ve_tls_sender_defer_task(
    ve_tls_producer * producer, ve_tls_key_queue * kq,
    ve_tls_send_task * task, int64_t next_ready_ms
) {
    producer->config.platform.mutex_lock(producer->mutex);
    if (ve_tls_key_queue_push_front_task(kq, task) == 0) {
        memset(task, 0, sizeof(*task));
        kq->inflight = 0;
        ve_tls_delayed_add_sorted(producer, kq, next_ready_ms);
        producer->send_cond_seq++;
        producer->config.platform.cond_broadcast(producer->send_cond);
        producer->config.platform.mutex_unlock(producer->mutex);
        if (!producer->use_global_env) {
            ve_tls_send_queue_wake(&producer->send_queue);
        }
        return;
    }
    producer->config.platform.mutex_unlock(producer->mutex);

    if (producer->persistent) {
        ve_tls_metrics_emit(producer, "persistent_reschedule_failed", task->start_id, task->end_id);
    } else {
        ve_tls_error error;
        memset(&error, 0, sizeof(error));
        error.http_code = -1;
        /* Borrowed literals are valid only during the synchronous callbacks. */
        error.error_code = "OutOfMemory";
        error.error_message = "failed to reschedule send task";
        error.transport_kind = VE_TLS_TRANSPORT_GENERIC;
        uint64_t logs = task->log_count > 0 ? (uint64_t)task->log_count : 1;
        ve_tls_metric_inc_u64(&producer->m_logs_dropped_total, logs);
        ve_tls_metric_inc_u64(&producer->m_bytes_dropped_total, task->batch_bytes);
        ve_tls_metrics_emit(producer, "send_reschedule_failed", task->start_id, task->end_id);
        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
        if (cbs.cb) {
            cbs.cb(VE_TLS_DROP_ERROR, task->batch_bytes, 0, NULL, error.error_message,
                NULL, cbs.cb_param, task->start_id, task->end_id);
        }
        if (cbs.cb2) {
            cbs.cb2(VE_TLS_DROP_ERROR, task->batch_bytes, 0, &error,
                NULL, cbs.cb2_param, task->start_id, task->end_id);
        }
    }
    ve_tls_sender_release_task(producer, task);
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_key_queue_finish(producer, kq);
    producer->config.platform.cond_signal(producer->send_cond);
    producer->config.platform.mutex_unlock(producer->mutex);
}

static int ve_tls_should_retain_auth_failure(
    ve_tls_producer * producer,
    const ve_tls_error * error,
    int64_t failed_cred_version
) {
    return producer && producer->persistent && failed_cred_version > 0 &&
        producer->config.persistent_auth_failure_policy == VE_TLS_PAUTH_RETAIN &&
        ve_tls_is_authentication_failure(error);
}

static void ve_tls_record_send_failure_metrics(
    ve_tls_producer * producer,
    const ve_tls_error * error,
    int64_t total_ms
) {
    if (!producer || !error) {
        return;
    }
    ve_tls_metric_inc_u64(&producer->m_requests_failed_total, 1);
    ve_tls_metrics_emit(producer, "send_failed", total_ms, error->http_code);
}

static void ve_tls_report_send_failure(
    ve_tls_producer * producer,
    const ve_tls_send_task * task,
    const ve_tls_error * error,
    size_t send_body_size,
    int64_t total_ms
) {
    if (!producer || !task || !error) {
        return;
    }
    ve_tls_record_send_failure_metrics(producer, error, total_ms);
    char * msg = ve_tls_error_build_message(error);
    ve_tls_persistent_on_delivery_failure(
        producer,
        error,
        task->log_count,
        task->batch_bytes,
        task->start_id,
        task->end_id);
    ve_tls_persistent_on_final_result(
        producer, VE_TLS_DROP_ERROR, task->start_id, task->end_id);
    ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
    if (cbs.cb) {
        cbs.cb(
            VE_TLS_DROP_ERROR,
            task->batch_bytes,
            send_body_size,
            error->request_id,
            msg,
            NULL,
            cbs.cb_param,
            task->start_id,
            task->end_id);
    }
    if (cbs.cb2) {
        cbs.cb2(
            VE_TLS_DROP_ERROR,
            task->batch_bytes,
            send_body_size,
            error,
            NULL,
            cbs.cb2_param,
            task->start_id,
            task->end_id);
    }
    ve_tls_free(msg);
}

static void ve_tls_report_send_closed(
    ve_tls_producer * producer,
    const ve_tls_send_task * task,
    const ve_tls_error * error,
    size_t send_body_size
) {
    if (!producer || !task || !error) {
        return;
    }
    ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
    char * msg = ve_tls_error_build_message(error);
    if (cbs.cb) {
        cbs.cb(
            VE_TLS_CLOSED,
            task->batch_bytes,
            send_body_size,
            error->request_id,
            msg,
            NULL,
            cbs.cb_param,
            task->start_id,
            task->end_id);
    }
    if (cbs.cb2) {
        cbs.cb2(
            VE_TLS_CLOSED,
            task->batch_bytes,
            send_body_size,
            error,
            NULL,
            cbs.cb2_param,
            task->start_id,
            task->end_id);
    }
    ve_tls_free(msg);
}

static void ve_tls_sender_report_memory_terminal(
    ve_tls_producer * producer,
    const ve_tls_send_task * task,
    ve_tls_delivery_diagnostic_reason reason,
    size_t send_body_size
) {
    if (!producer || !task) {
        return;
    }
    ve_tls_error error;
    memset(&error, 0, sizeof(error));
    if (reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED) {
        ve_tls_sender_set_synthetic_error(
            &error, "ProducerClosed", "producer closed", 0);
    } else {
        ve_tls_sender_set_synthetic_error(
            &error, "RetryRetentionExpired", "memory retry retention expired", 0);
    }
    int64_t elapsed_ms = -1;
    if (task->delivery_started && producer->config.platform.time_ms) {
        int64_t now_ms = producer->config.platform.time_ms();
        elapsed_ms = now_ms >= task->delivery_start_ms
            ? now_ms - task->delivery_start_ms
            : 0;
    }
    int rewrite_active = producer->config.rewrite_log_time_on_send && !task->is_raw;
    size_t diag_raw = task->last_actual_raw_body_size > 0
        ? task->last_actual_raw_body_size
        : task->raw_body_size;
    size_t diag_send = send_body_size > 0
        ? send_body_size
        : (task->last_actual_send_body_size > 0
            ? task->last_actual_send_body_size
            : (rewrite_active ? 0 : task->body_size));
    size_t cb_send = send_body_size > 0
        ? send_body_size
        : task->last_actual_send_body_size;
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
        reason,
        task,
        &error,
        diag_raw,
        diag_send,
        elapsed_ms,
        0);
    if (reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED) {
        ve_tls_report_send_closed(producer, task, &error, cb_send);
    } else {
        ve_tls_report_send_failure(producer, task, &error, cb_send, elapsed_ms >= 0 ? elapsed_ms : 0);
    }
    ve_tls_error_free_fields(&error);
}

static void ve_tls_sender_report_memory_requeue_failure(
    ve_tls_producer * producer,
    const ve_tls_send_task * task,
    int closing,
    size_t send_body_size,
    int64_t total_ms
) {
    if (!producer || !task) {
        return;
    }
    ve_tls_error error;
    memset(&error, 0, sizeof(error));
    /* These literals are borrowed deliberately: this path includes allocator
     * exhaustion, so reporting must not require another allocation. */
    error.http_code = -1;
    error.transport_kind = VE_TLS_TRANSPORT_GENERIC;
    error.transport_code = 0;
    error.retryable = 0;
    error.error_code = closing ? "ProducerClosed" : "OutOfMemory";
    error.error_message = closing
        ? "producer closed while retaining memory batch"
        : "failed to retain memory batch";
    int64_t elapsed_ms = total_ms >= 0 ? total_ms : 0;
    if (task->delivery_started && producer->config.platform.time_ms) {
        int64_t now_ms = producer->config.platform.time_ms();
        elapsed_ms = now_ms >= task->delivery_start_ms
            ? now_ms - task->delivery_start_ms
            : 0;
    }
    ve_tls_delivery_diagnostic_reason reason = closing
        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
    int rewrite_active = producer->config.rewrite_log_time_on_send && !task->is_raw;
    size_t diag_raw = task->last_actual_raw_body_size > 0
        ? task->last_actual_raw_body_size
        : task->raw_body_size;
    size_t diag_send = send_body_size > 0
        ? send_body_size
        : (task->last_actual_send_body_size > 0
            ? task->last_actual_send_body_size
            : (rewrite_active ? 0 : task->body_size));
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
        reason,
        task,
        &error,
        diag_raw,
        diag_send,
        elapsed_ms,
        0);
    if (closing) {
        ve_tls_report_send_closed(producer, task, &error, send_body_size);
    } else {
        ve_tls_report_send_failure(
            producer, task, &error, send_body_size, elapsed_ms);
    }
}

/* A retryable failure exhausts only the current bounded attempt budget for a
 * persistent batch. Keep the live task in the keyed queue, leave the WAL
 * unacknowledged, and schedule another cycle with jittered exponential
 * backoff. The process-local cycle count is deliberately capped before it is
 * passed to pow(3); the resulting delay is capped at five minutes.
 *
 * Return values:
 *   0  not a persistent retry-cycle failure
 *   1  task ownership moved back to the delayed queue
 *  -1  task remains durable only (producer is closing/stopped or requeue OOM)
 */
static int ve_tls_handle_persistent_retry_cycle_failure(
    ve_tls_producer * producer,
    ve_tls_key_queue * kq,
    ve_tls_send_task * task,
    const ve_tls_error * error,
    int64_t total_ms,
    int entered_breaker,
    int half_open_guard
) {
    if (!producer || !kq || !task || !error ||
        !producer->persistent || !error->retryable) {
        return 0;
    }

    ve_tls_record_send_failure_metrics(producer, error, total_ms);
    if (entered_breaker) {
        if (half_open_guard) {
            ve_tls_breaker_leave_half_open(producer, 0);
        } else {
            ve_tls_breaker_on_final_result(producer, 0);
        }
    }
    ve_tls_key_breaker_on_final_result(producer, kq, 0);

    if (task->persistent_retry_cycle <
        VE_TLS_PERSISTENT_RETRY_CYCLE_EXPONENT_CAP) {
        task->persistent_retry_cycle++;
    }
    ve_tls_retry_policy cycle_policy = producer->config.retry_policy;
    if (cycle_policy.initial_interval_ms <= 0) {
        cycle_policy.initial_interval_ms = 500;
    }
    cycle_policy.max_interval_ms =
        VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS;
    int64_t delay_ms = ve_tls_retry_next_interval_ms(
        &cycle_policy, task->persistent_retry_cycle);
    if (delay_ms < 1) {
        delay_ms = 1;
    }
    if (delay_ms > VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS) {
        delay_ms = VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS;
    }
    int64_t now_ms = producer->config.platform.time_ms
        ? producer->config.platform.time_ms()
        : 0;
    int64_t next_ready_ms = now_ms > INT64_MAX - delay_ms
        ? INT64_MAX
        : now_ms + delay_ms;

    ve_tls_send_task retained_snapshot = *task;
    int rewrite_active = producer->config.rewrite_log_time_on_send && !retained_snapshot.is_raw;
    size_t retained_raw = retained_snapshot.last_actual_raw_body_size > 0
        ? retained_snapshot.last_actual_raw_body_size
        : retained_snapshot.raw_body_size;
    size_t retained_send = retained_snapshot.last_actual_send_body_size > 0
        ? retained_snapshot.last_actual_send_body_size
        : (rewrite_active ? 0 : retained_snapshot.body_size);
    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->closing || producer->stop ||
        ve_tls_key_queue_push_front_task(kq, task) != 0) {
        int closing = producer->closing || producer->stop;
        producer->config.platform.mutex_unlock(producer->mutex);
        ve_tls_sender_emit_diagnostic(
            producer,
            VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_RETAINED,
            closing
                ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE,
            &retained_snapshot,
            error,
            retained_raw,
            retained_send,
            -1,
            0);
        ve_tls_metrics_emit(
            producer,
            closing
                ? "persistent_retry_persisted_for_recovery"
                : "persistent_retry_reschedule_failed",
            task->start_id,
            task->end_id);
        return -1;
    }
    memset(task, 0, sizeof(*task));
    kq->inflight = 0;
    if (kq->breaker_open_until_ms > next_ready_ms) {
        next_ready_ms = kq->breaker_open_until_ms;
    }
    ve_tls_delayed_add_sorted(producer, kq, next_ready_ms);
    producer->send_cond_seq++;
    producer->config.platform.cond_broadcast(producer->send_cond);
    producer->config.platform.mutex_unlock(producer->mutex);
    if (!producer->use_global_env) {
        ve_tls_send_queue_wake(&producer->send_queue);
    }
    int64_t effective_delay_ms = next_ready_ms >= now_ms ? (next_ready_ms - now_ms) : 0;
    ve_tls_metrics_emit(
        producer, "persistent_retry_cycle_delayed", effective_delay_ms, 0);
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_RETRY_SCHEDULED,
        VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
        &retained_snapshot,
        error,
        retained_raw,
        retained_send,
        -1,
        effective_delay_ms);
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_RETAINED,
        VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
        &retained_snapshot,
        error,
        retained_raw,
        retained_send,
        -1,
        effective_delay_ms);
    if (producer->use_global_env) {
        ve_tls_env_notify(producer);
    }
    return 1;
}

static int ve_tls_handle_memory_retry_cycle_failure(
    ve_tls_producer * producer,
    ve_tls_key_queue * kq,
    ve_tls_send_task * task,
    const ve_tls_error * error,
    int64_t total_ms,
    int entered_breaker,
    int half_open_guard
) {
    if (!producer || !kq || !task || !error || producer->persistent ||
        producer->config.memory_retry_retention_ms <= 0 || !error->retryable) {
        return 0;
    }

    int64_t now_ms = producer->config.platform.time_ms
        ? producer->config.platform.time_ms()
        : 0;
    if (!task->delivery_started) {
        task->delivery_started = 1;
        task->delivery_start_ms = now_ms;
    }
    if (task->memory_retry_deadline_ms <= 0) {
        int64_t retention_ms = producer->config.memory_retry_retention_ms;
        task->memory_retry_deadline_ms = task->delivery_start_ms > INT64_MAX - retention_ms
            ? INT64_MAX
            : task->delivery_start_ms + retention_ms;
    }
    if (now_ms >= task->memory_retry_deadline_ms) {
        return 0;
    }

    if (task->memory_retry_cycle < VE_TLS_PERSISTENT_RETRY_CYCLE_EXPONENT_CAP) {
        task->memory_retry_cycle++;
    }
    ve_tls_retry_policy cycle_policy = producer->config.retry_policy;
    if (cycle_policy.initial_interval_ms <= 0) {
        cycle_policy.initial_interval_ms = 1;
    }
    if (cycle_policy.max_interval_ms <= 0 ||
        cycle_policy.max_interval_ms > VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS) {
        cycle_policy.max_interval_ms = VE_TLS_PERSISTENT_RETRY_CYCLE_MAX_DELAY_MS;
    }
    int64_t delay_ms = ve_tls_retry_next_interval_ms(
        &cycle_policy, task->memory_retry_cycle);
    if (delay_ms < 1) {
        delay_ms = 1;
    }
    int64_t remaining_ms = task->memory_retry_deadline_ms - now_ms;
    if (delay_ms > remaining_ms) {
        delay_ms = remaining_ms;
    }
    if (delay_ms < 1) {
        return 0;
    }
    if (entered_breaker) {
        if (half_open_guard) {
            ve_tls_breaker_leave_half_open(producer, 0);
        } else {
            ve_tls_breaker_on_final_result(producer, 0);
        }
    }
    ve_tls_key_breaker_on_final_result(producer, kq, 0);
    int64_t next_ready_ms = now_ms > INT64_MAX - delay_ms
        ? INT64_MAX
        : now_ms + delay_ms;
    task->memory_retry_retained = 1;
    ve_tls_send_task retained_snapshot = *task;

    producer->config.platform.mutex_lock(producer->mutex);
    if (producer->closing || producer->stop) {
        producer->config.platform.mutex_unlock(producer->mutex);
        return -2;
    }
    if (ve_tls_key_queue_push_front_task(kq, task) != 0) {
        producer->config.platform.mutex_unlock(producer->mutex);
        return -1;
    }
    memset(task, 0, sizeof(*task));
    kq->inflight = 0;
    if (kq->breaker_open_until_ms > next_ready_ms) {
        next_ready_ms = kq->breaker_open_until_ms;
    }
    if (retained_snapshot.memory_retry_deadline_ms > 0 &&
        next_ready_ms > retained_snapshot.memory_retry_deadline_ms) {
        next_ready_ms = retained_snapshot.memory_retry_deadline_ms;
    }
    ve_tls_delayed_add_sorted(producer, kq, next_ready_ms);
    producer->send_cond_seq++;
    producer->config.platform.cond_broadcast(producer->send_cond);
    producer->config.platform.mutex_unlock(producer->mutex);
    if (!producer->use_global_env) {
        ve_tls_send_queue_wake(&producer->send_queue);
    }
    int64_t effective_delay_ms = next_ready_ms >= now_ms ? (next_ready_ms - now_ms) : 0;
    ve_tls_metrics_emit(producer, "memory_retry_cycle_delayed", effective_delay_ms, total_ms);
    int rewrite_active = producer->config.rewrite_log_time_on_send && !retained_snapshot.is_raw;
    size_t retained_raw = retained_snapshot.last_actual_raw_body_size > 0
        ? retained_snapshot.last_actual_raw_body_size
        : retained_snapshot.raw_body_size;
    size_t retained_send = retained_snapshot.last_actual_send_body_size > 0
        ? retained_snapshot.last_actual_send_body_size
        : (rewrite_active ? 0 : retained_snapshot.body_size);
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_RETRY_SCHEDULED,
        VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
        &retained_snapshot,
        error,
        retained_raw,
        retained_send,
        -1,
        effective_delay_ms);
    ve_tls_sender_emit_diagnostic(
        producer,
        VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_RETAINED,
        VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
        &retained_snapshot,
        error,
        retained_raw,
        retained_send,
        -1,
        effective_delay_ms);
    return 1;
}

static int ve_tls_wait_for_static_credentials_update(
    ve_tls_producer * producer,
    int64_t failed_cred_version
) {
    if (!producer || failed_cred_version <= 0) {
        return 0;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    while (!producer->closing && !producer->stop &&
           __atomic_load_n(&producer->static_cred_version, __ATOMIC_ACQUIRE) ==
               failed_cred_version) {
        producer->config.platform.cond_wait(producer->send_cond, producer->mutex);
    }
    int resume = !producer->closing && !producer->stop &&
        __atomic_load_n(&producer->static_cred_version, __ATOMIC_ACQUIRE) !=
            failed_cred_version;
    producer->config.platform.mutex_unlock(producer->mutex);
    return resume;
}

static int ve_tls_sender_resolve_payload(ve_tls_producer * producer, const ve_tls_send_task * task, const unsigned char ** out_body, size_t * out_body_size, size_t * out_raw_body_size, const char ** out_compress_type) {
    if (!producer || !task || !out_body || !out_body_size || !out_raw_body_size || !out_compress_type) {
        return -1;
    }
    const unsigned char * body = task->body;
    size_t body_size = task->body_size;
    size_t raw_body_size = task->raw_body_size > 0 ? task->raw_body_size : task->body_size;
    const char * compress_type = "none";

    if (task->precompressed && task->precompressed_size > 0) {
        body = task->precompressed;
        body_size = task->precompressed_size;
        compress_type = producer->config.compress_type ? producer->config.compress_type : "none";
    }
    if (!body || body_size == 0) {
        return -1;
    }
    if (raw_body_size == 0) {
        raw_body_size = body_size;
    }

    *out_body = body;
    *out_body_size = body_size;
    *out_raw_body_size = raw_body_size;
    *out_compress_type = compress_type;
    return 0;
}

typedef struct {
    const unsigned char * data;
    size_t size;
    size_t raw_size;
    const char * compress_type;
    int64_t earliest;
    int64_t latest;
    int64_t sampled_ms;
    unsigned char wire_md5[16];
    int has_wire_md5;
    int rewritten;
    int32_t rewritten_logs;
    int64_t max_delay_ms;
    unsigned char * owned_buf;
    size_t scratch_reserved;
    int scratch_holds_token;
} ve_tls_attempt_payload;

static void ve_tls_attempt_payload_release(
    ve_tls_producer * producer,
    ve_tls_attempt_payload * payload
) {
    if (!payload) {
        return;
    }
    unsigned char * buf = payload->owned_buf;
    size_t reserved = payload->scratch_reserved;
    int holds_token = payload->scratch_holds_token;
    memset(payload, 0, sizeof(*payload));
    /* Free payload memory before waking budget waiters. */
    ve_tls_payload_free(buf);
    if (producer && (reserved > 0 || holds_token)) {
        ve_tls_producer_release_sender_scratch(producer, reserved, holds_token);
    }
}

static int ve_tls_sender_sample_send_time(
    const ve_tls_producer * producer,
    int64_t * out_time_ms,
    uint32_t * out_time_ns,
    int32_t * out_has_time_ns
) {
    *out_time_ms = 0;
    *out_time_ns = 0;
    *out_has_time_ns = 0;
    if (!producer) {
        return 0;
    }
    if (producer->config.enable_time_ns) {
        if (producer->config.platform.time_unix_ns) {
            int64_t ns = producer->config.platform.time_unix_ns();
            if (ns > 0) {
                int64_t ms = ns / 1000000LL;
                int64_t rem = ns % 1000000LL;
                if (ms > 0) {
                    *out_time_ms = ms;
                    *out_time_ns = (uint32_t)rem;
                    *out_has_time_ns = 1;
                    return 1;
                }
            }
        }
        int64_t ms = producer->config.platform.time_ms
            ? producer->config.platform.time_ms()
            : 0;
        if (ms > 0) {
            *out_time_ms = ms;
            *out_time_ns = 0;
            *out_has_time_ns = 1;
            return 1;
        }
        return 0;
    }
    int64_t ms = producer->config.platform.time_ms
        ? producer->config.platform.time_ms()
        : 0;
    if (ms > 0) {
        *out_time_ms = ms;
        *out_time_ns = 0;
        *out_has_time_ns = 0;
        return 1;
    }
    return 0;
}

static int ve_tls_sender_prepare_attempt_payload_internal(
    ve_tls_producer * producer,
    ve_tls_send_task * task,
    const unsigned char * default_data,
    size_t default_size,
    size_t default_raw_size,
    const char * default_compress_type,
    int enforce_size_limits,
    int estimate_only,
    int64_t retry_deadline_ms,
    int64_t retention_deadline_ms,
    size_t * out_est_wire_size,
    ve_tls_attempt_payload * out,
    ve_tls_error * out_error
) {
    if (!producer || !task || (!estimate_only && !out) || (estimate_only && !out_est_wire_size)) {
        return -1;
    }
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (out_est_wire_size) {
        *out_est_wire_size = 0;
    }
    if (!producer->config.rewrite_log_time_on_send || task->is_raw) {
        if (estimate_only) {
            *out_est_wire_size = default_size;
            return 0;
        }
        out->data = default_data;
        out->size = default_size;
        out->raw_size = default_raw_size;
        out->compress_type = default_compress_type;
        out->earliest = task->earliest;
        out->latest = task->latest;
        if (task->has_wire_md5) {
            memcpy(out->wire_md5, task->wire_md5, sizeof(out->wire_md5));
            out->has_wire_md5 = 1;
        }
        return 0;
    }

    assert(task->has_raw_body_crc32);
    if (!task->body || task->body_size == 0) {
        ve_tls_sender_set_synthetic_error(out_error, "ClientError", "invalid send payload", 0);
        return -1;
    }

    /* Estimate peak temporary Arena scratch up front (covering snapshot+rewrite
     * phase and rewrite+compress phase, which never overlap). Reserving peak_budget
     * under a single forward-progress token avoids both deadlocks and silent
     * compression fallback under tight memory + BPS limits. */
    const char * cfg_compress = producer->config.compress_type
        ? producer->config.compress_type
        : "none";
    size_t log_overhead = (size_t)(task->log_count > 0 ? task->log_count : 1);
    size_t pb_budget = task->body_size;
    if (log_overhead <= ((SIZE_MAX - 64) / 16) && pb_budget <= SIZE_MAX - (log_overhead * 16 + 64)) {
        pb_budget += log_overhead * 16 + 64;
    } else {
        pb_budget = SIZE_MAX;
    }
    if (pb_budget == SIZE_MAX) {
        ve_tls_sender_set_synthetic_error(
            out_error, "MemoryAllocFailed", "send rewrite scratch estimate overflow", 0);
        return -1;
    }
    size_t peak_phase_a = (task->body_size <= SIZE_MAX - pb_budget)
        ? (task->body_size + pb_budget)
        : SIZE_MAX;
    size_t peak_phase_b = pb_budget;
    if (!ve_tls_should_skip_compress(cfg_compress, pb_budget)) {
        size_t comp_bound = ve_tls_compress_scratch_bound(pb_budget);
        if (comp_bound == SIZE_MAX || pb_budget > SIZE_MAX - comp_bound) {
            peak_phase_b = SIZE_MAX;
        } else {
            peak_phase_b = pb_budget + comp_bound;
        }
    }
    size_t peak_budget = peak_phase_a > peak_phase_b ? peak_phase_a : peak_phase_b;
    if (peak_budget == SIZE_MAX) {
        ve_tls_sender_set_synthetic_error(
            out_error, "MemoryAllocFailed", "send rewrite peak scratch estimate overflow", 0);
        return -1;
    }

    int64_t wait_deadline = retention_deadline_ms;
    if (retry_deadline_ms > 0 &&
        (wait_deadline <= 0 || retry_deadline_ms < wait_deadline)) {
        wait_deadline = retry_deadline_ms;
    }

    int holds_token = 0;
    int reserve_rc = ve_tls_producer_reserve_sender_scratch_deadline(
        producer, peak_budget, 1, wait_deadline, &holds_token);
    if (reserve_rc != 0) {
        if (reserve_rc == VE_TLS_SCRATCH_WAIT_CLOSED) {
            ve_tls_sender_set_synthetic_error(
                out_error, "ProducerClosed", "producer closed while preparing send payload", 0);
            return -1;
        }
        if (reserve_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
            int64_t exp_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            if (retention_deadline_ms > 0 && exp_now >= retention_deadline_ms) {
                ve_tls_sender_set_synthetic_error(
                    out_error, "RetryRetentionExpired", "memory retry retention expired", 0);
            } else {
                ve_tls_sender_set_synthetic_error(
                    out_error, "RetryBudgetExceeded", "retry budget exhausted", 1);
            }
            return VE_TLS_SCRATCH_WAIT_DEADLINE;
        }
        ve_tls_sender_set_synthetic_error(
            out_error, "MemoryAllocFailed", "failed to reserve memory for send time rewrite", 0);
        return -1;
    }

    /* Step 1: Verify original raw protobuf CRC32 before copying. */
    if (ve_tls_wal_crc32(task->body, task->body_size) != task->raw_body_crc32) {
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        task->integrity_failed = 1;
        ve_tls_metrics_emit(producer, "pb_batch_crc_mismatch", task->start_id, task->end_id);
        ve_tls_sender_set_synthetic_error(
            out_error, "PayloadIntegrityFailed", "raw payload modified before send rewrite", 0);
        return -1;
    }

    /* Step 2: Materialize a private snapshot and verify BOTH snapshot and
     * original CRC32 BEFORE any two-pass protobuf parse runs on it. */
    unsigned char * snapshot = (unsigned char *)ve_tls_payload_malloc(task->body_size);
    if (!snapshot) {
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        ve_tls_sender_set_synthetic_error(
            out_error, "MemoryAllocFailed", "unable to allocate stable rewrite snapshot", 0);
        return -1;
    }
    memcpy(snapshot, task->body, task->body_size);

#if defined(VE_TLS_PB_TEST_HOOKS)
    if (ve_tls_test_after_rewrite_copy) {
        ve_tls_test_after_rewrite_copy(task, snapshot, task->body_size);
    }
#endif

    if (ve_tls_wal_crc32(snapshot, task->body_size) != task->raw_body_crc32 ||
        ve_tls_wal_crc32(task->body, task->body_size) != task->raw_body_crc32) {
        ve_tls_payload_free(snapshot);
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        task->integrity_failed = 1;
        ve_tls_metrics_emit(producer, "pb_batch_crc_mismatch", task->start_id, task->end_id);
        ve_tls_sender_set_synthetic_error(
            out_error, "PayloadIntegrityFailed", "raw payload modified during send rewrite copy", 0);
        return -1;
    }

    /* Sample wall clock AFTER buffer waits complete so the timestamp matches
     * actual transmission time even across midnight under contention. */
    int64_t send_time_ms = 0;
    uint32_t send_time_ns = 0;
    int32_t has_time_ns = 0;
    int valid_clock = ve_tls_sender_sample_send_time(
        producer, &send_time_ms, &send_time_ns, &has_time_ns);

    unsigned char * send_pb = NULL;
    size_t send_pb_size = 0;
    int32_t rewritten_logs = 0;
    int64_t max_delay_ms = 0;
    if (valid_clock) {
        int rrc = ve_tls_pb_rewrite_batch_time(
            snapshot,
            task->body_size,
            send_time_ms,
            send_time_ns,
            has_time_ns,
            &send_pb,
            &send_pb_size,
            &rewritten_logs,
            &max_delay_ms);
        ve_tls_payload_free(snapshot);
        snapshot = NULL;
        if (rrc == -1) {
            ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
            ve_tls_sender_set_synthetic_error(
                out_error, "MemoryAllocFailed", "unable to allocate rewritten batch buffer", 0);
            return -1;
        }
        if (rrc != 0 || !send_pb || send_pb_size == 0) {
            ve_tls_payload_free(send_pb);
            ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
            task->integrity_failed = 1;
            ve_tls_metrics_emit(producer, "pb_batch_invalid", task->start_id, 0);
            ve_tls_sender_set_synthetic_error(
                out_error, "InvalidProtobuf", "failed to rewrite protobuf batch timestamps", 0);
            return -1;
        }
    } else {
        send_pb = snapshot;
        send_pb_size = task->body_size;
        snapshot = NULL;
    }

    size_t bad_offset = 0;
    if (!ve_tls_pb_validate_batch(send_pb, send_pb_size, task->log_count, &bad_offset)) {
        ve_tls_payload_free(send_pb);
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        task->integrity_failed = 1;
        ve_tls_metrics_emit(producer, "pb_batch_invalid", task->start_id, (int64_t)bad_offset);
        ve_tls_sender_set_synthetic_error(
            out_error, "InvalidProtobuf", "rewritten protobuf batch invalid", 0);
        return -1;
    }

    uint32_t send_pb_crc32 = ve_tls_wal_crc32(send_pb, send_pb_size);
    if (enforce_size_limits &&
        producer->config.agg_strategy == 1 &&
        producer->config.agg_max_raw_bytes_per_request > 0 &&
        send_pb_size > (size_t)producer->config.agg_max_raw_bytes_per_request) {
        ve_tls_payload_free(send_pb);
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        ve_tls_sender_set_synthetic_error(
            out_error, "PayloadTooLarge", "payload too large after time rewrite", 0);
        return -1;
    }

    /* Step 3: Compress into Arena (budget already covered by peak_budget),
     * re-verify send_pb CRC32, and immediately free send_pb before network I/O. */
    unsigned char * final_buf = send_pb;
    size_t final_size = send_pb_size;
    const char * final_compress = "none";
    if (!ve_tls_should_skip_compress(cfg_compress, send_pb_size)) {
        ve_tls_bytes compressed = {0};
        int crc = ve_tls_compress_apply_payload(cfg_compress, send_pb, send_pb_size, &compressed);
        if (crc != 0 || !compressed.data || compressed.size == 0) {
            ve_tls_payload_free(compressed.data);
            ve_tls_payload_free(send_pb);
            ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
            ve_tls_sender_set_synthetic_error(
                out_error,
                "ClientError",
                crc == -1 ? "compress failed" : "unsupported compress_type",
                0);
            return -1;
        }
#if defined(VE_TLS_PB_TEST_HOOKS)
        if (ve_tls_test_after_rewrite_compress) {
            ve_tls_test_after_rewrite_compress(task, send_pb, send_pb_size, compressed.data, compressed.size);
        }
#endif
        if (ve_tls_wal_crc32(send_pb, send_pb_size) != send_pb_crc32) {
            ve_tls_payload_free(compressed.data);
            ve_tls_payload_free(send_pb);
            ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
            task->integrity_failed = 1;
            ve_tls_metrics_emit(producer, "pb_compress_source_changed", task->start_id, task->end_id);
            ve_tls_sender_set_synthetic_error(
                out_error, "PayloadIntegrityFailed", "compress source modified during rewrite", 0);
            return -1;
        }
        ve_tls_payload_free(send_pb);
        send_pb = NULL;
        final_buf = compressed.data;
        final_size = compressed.size;
        final_compress = cfg_compress;
    }

    if (estimate_only) {
        ve_tls_payload_free(final_buf);
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        *out_est_wire_size = final_size;
        return 0;
    }

    /* Step 4: Check final wire size limit, compact the oversized compression
     * output buffer (if compressed) so held memory matches accounted scratch,
     * shrink scratch reservation to the exact allocated capacity, and lock wire MD5. */
    if (enforce_size_limits &&
        producer->config.agg_strategy == 1 &&
        producer->config.agg_max_compressed_bytes_per_request > 0 &&
        final_size > (size_t)producer->config.agg_max_compressed_bytes_per_request) {
        ve_tls_payload_free(final_buf);
        ve_tls_producer_release_sender_scratch(producer, peak_budget, holds_token);
        ve_tls_sender_set_synthetic_error(
            out_error, "PayloadTooLarge", "payload too large after compression", 0);
        return -1;
    }

    if (send_pb == NULL) {
        /* Compact oversized worst-case codec output buffer into an exact-fit
         * Arena allocation now that send_pb has already been freed (so
         * alloc_bytes + final_size stays strictly within peak_budget). */
        size_t alloc_bytes = ve_tls_payload_alloc_size(final_buf);
        if (final_size < alloc_bytes && final_size <= pb_budget) {
            unsigned char * compact = (unsigned char *)ve_tls_payload_malloc(final_size);
            if (compact) {
                memcpy(compact, final_buf, final_size);
                ve_tls_payload_free(final_buf);
                final_buf = compact;
            }
        }
    }

    size_t held_bytes = ve_tls_payload_alloc_size(final_buf);
    if (held_bytes < final_size) {
        held_bytes = final_size;
    }
    size_t final_scratch = peak_budget;
    if (peak_budget > held_bytes) {
        ve_tls_producer_release_sender_scratch(producer, peak_budget - held_bytes, 0);
        final_scratch = held_bytes;
    }

    ve_tls_md5(final_buf, final_size, out->wire_md5);
    if (send_pb != NULL) {
#if defined(VE_TLS_PB_TEST_HOOKS)
        if (ve_tls_test_after_rewrite_compress) {
            ve_tls_test_after_rewrite_compress(task, send_pb, send_pb_size, final_buf, final_size);
        }
#endif
        if (ve_tls_wal_crc32(send_pb, send_pb_size) != send_pb_crc32) {
            ve_tls_payload_free(final_buf);
            ve_tls_producer_release_sender_scratch(producer, final_scratch, holds_token);
            task->integrity_failed = 1;
            ve_tls_metrics_emit(producer, "pb_batch_crc_mismatch", task->start_id, task->end_id);
            ve_tls_sender_set_synthetic_error(
                out_error, "PayloadIntegrityFailed", "rewritten uncompressed payload modified before wire lock", 0);
            return -1;
        }
    }
#if defined(VE_TLS_PB_TEST_HOOKS)
    if (ve_tls_test_after_rewrite_wire_lock) {
        ve_tls_test_after_rewrite_wire_lock(task, final_buf, final_size);
    }
#endif

    out->data = final_buf;
    out->size = final_size;
    out->raw_size = send_pb_size;
    out->compress_type = final_compress;
    out->earliest = valid_clock ? send_time_ms : task->earliest;
    out->latest = valid_clock ? send_time_ms : task->latest;
    out->sampled_ms = valid_clock ? send_time_ms : 0;
    out->has_wire_md5 = 1;
    out->rewritten = valid_clock ? 1 : 0;
    out->rewritten_logs = rewritten_logs;
    out->max_delay_ms = max_delay_ms;
    out->owned_buf = final_buf;
    out->scratch_reserved = final_scratch;
    out->scratch_holds_token = holds_token;
    return 0;
}

static int ve_tls_sender_estimate_attempt_wire_size(
    ve_tls_producer * producer,
    ve_tls_send_task * task,
    size_t default_size,
    int64_t retry_deadline_ms,
    int64_t retention_deadline_ms,
    size_t * out_est_wire_size,
    ve_tls_error * out_error
) {
    return ve_tls_sender_prepare_attempt_payload_internal(
        producer, task, NULL, default_size, default_size, "none",
        0, 1, retry_deadline_ms, retention_deadline_ms, out_est_wire_size, NULL, out_error);
}

static int ve_tls_sender_prepare_attempt_payload(
    ve_tls_producer * producer,
    ve_tls_send_task * task,
    const unsigned char * default_data,
    size_t default_size,
    size_t default_raw_size,
    const char * default_compress_type,
    int64_t retry_deadline_ms,
    int64_t retention_deadline_ms,
    ve_tls_attempt_payload * out,
    ve_tls_error * out_error
) {
    return ve_tls_sender_prepare_attempt_payload_internal(
        producer, task, default_data, default_size, default_raw_size,
        default_compress_type, 1, 0, retry_deadline_ms, retention_deadline_ms, NULL, out, out_error);
}

static int ve_tls_send_put_logs(
    ve_tls_producer * producer,
    const char * access_key_id,
    const char * access_key_secret,
    const char * security_token,
    const char * api_key,
    const char * actual_compress_type,
    const unsigned char * body,
    size_t body_size,
    size_t raw_body_size,
    const unsigned char * expected_wire_md5,
    int32_t log_count,
    int64_t earliest,
    int64_t latest,
    const char * hash_key,
    int64_t request_timeout_cap_ms,
    int64_t retry_budget_deadline_ms,
    int64_t retention_deadline_ms,
    ve_tls_send_task * diagnostic_task,
    int * out_transport_called,
    ve_tls_error * out_error
) {
    if (out_transport_called) {
        *out_transport_called = 0;
    }
    if (out_error) {
        ve_tls_error_free_fields(out_error);
    }
    if (!producer || !body || body_size == 0 || raw_body_size == 0) {
        ve_tls_error_set_client(out_error, "invalid request");
        return -1;
    }
    VE_TLS_ALLOC_SITE("sender_send_putlogs");
    int64_t cfg_version = __atomic_load_n(&producer->send_cfg_version, __ATOMIC_ACQUIRE);
    if (g_send_cfg_cache.producer != producer || g_send_cfg_cache.version != cfg_version) {
        int cfg_rc = ve_tls_send_cfg_cache_refresh(producer, &g_send_cfg_cache);
        if (cfg_rc != 0) {
            if (cfg_rc == -2) {
                ve_tls_error_set_client(out_error, "build url failed");
            } else {
                ve_tls_error_set_client(out_error, "snapshot config failed");
            }
            return -1;
        }
    }
    const ve_tls_send_cfg_cache * cfg = &g_send_cfg_cache;
    if (!cfg->url || !cfg->host || !cfg->query) {
        ve_tls_error_set_client(out_error, "build url failed");
        return -1;
    }
    char * headers = NULL;
    size_t hlen = 0;
    size_t hcap = 0;
    int headers_pooled = 0;

    char raw_size[32];
    snprintf(raw_size, sizeof(raw_size), "%zu", raw_body_size);
    char count[32];
    snprintf(count, sizeof(count), "%d", log_count);
    char earliest_s[32];
    snprintf(earliest_s, sizeof(earliest_s), "%lld", (long long)earliest);
    char latest_s[32];
    snprintf(latest_s, sizeof(latest_s), "%lld", (long long)latest);
    const char * compress_type = actual_compress_type ? actual_compress_type : (cfg->compress_type ? cfg->compress_type : "none");
    unsigned char md5_raw[16];
    char content_md5[33];
    ve_tls_md5(body, body_size, md5_raw);
    if (expected_wire_md5 && memcmp(md5_raw, expected_wire_md5, sizeof(md5_raw)) != 0) {
        if (diagnostic_task) {
            diagnostic_task->integrity_failed = 1;
            ve_tls_metrics_emit(producer, "pb_wire_integrity_failed", diagnostic_task->start_id, diagnostic_task->end_id);
        }
        ve_tls_sender_set_synthetic_error(out_error, "PayloadIntegrityFailed", "wire payload modified before transmit", 0);
        return -1;
    }
    ve_tls_hex_upper(md5_raw, sizeof(md5_raw), content_md5, sizeof(content_md5));

    if (ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "Content-Type", "application/x-protobuf") != 0 ||
        ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "Content-MD5", content_md5) != 0 ||
        ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "x-tls-apiversion", cfg->api_version ? cfg->api_version : VE_TLS_C_SDK_API_VERSION) != 0 ||
        ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "x-tls-bodyrawsize", raw_size) != 0 ||
        ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "x-tls-compresstype", compress_type) != 0) {
        ve_tls_header_buf_release(producer, headers, headers_pooled);
        ve_tls_error_set_client(out_error, "build headers failed");
        return -1;
    }
    const char * hk = hash_key;
    if (!hk || hk[0] == 0) {
        hk = cfg->default_hash_key;
    }
    if (!hk) {
        hk = "";
    }
    if (ve_tls_headers_append(producer, &headers, &hlen, &hcap, &headers_pooled, "x-tls-hashkey", hk) != 0) {
        ve_tls_header_buf_release(producer, headers, headers_pooled);
        ve_tls_error_set_client(out_error, "build headers failed");
        return -1;
    }

    char * signed_headers = NULL;
    int signed_pooled = 0;
    size_t signed_len = 0;
    size_t signed_cap = 0;
    int api_key_headers = api_key && api_key[0] != 0;
    if (api_key_headers) {
        signed_headers = headers;
        signed_len = hlen;
        signed_cap = hcap;
        signed_pooled = headers_pooled;
        headers = NULL;
        hlen = 0;
        hcap = 0;
        headers_pooled = 0;
    } else {
        int sign_ok = ve_tls_sign_v4_append(
            access_key_id,
            access_key_secret,
            security_token,
            cfg->region ? cfg->region : "",
            "TLS",
            "POST",
            cfg->host ? cfg->host : "",
            "/PutLogs",
            cfg->query ? cfg->query : "",
            body,
            body_size,
            headers,
            &signed_headers
        );
        if (sign_ok != 0) {
            ve_tls_header_buf_release(producer, headers, headers_pooled);
            ve_tls_error_set_client(out_error, "sign request failed");
            return -1;
        }
        signed_len = signed_headers ? strlen(signed_headers) : 0;
        signed_cap = signed_len + 1;
        ve_tls_headers_try_use_pool(producer, &signed_headers, signed_len, &signed_cap, &signed_pooled);
    }
    if (ve_tls_headers_append(producer, &signed_headers, &signed_len, &signed_cap, &signed_pooled, "log-count", count) != 0 ||
        ve_tls_headers_append(producer, &signed_headers, &signed_len, &signed_cap, &signed_pooled, "earliest-log-time", earliest_s) != 0 ||
        ve_tls_headers_append(producer, &signed_headers, &signed_len, &signed_cap, &signed_pooled, "latest-log-time", latest_s) != 0) {
        ve_tls_header_buf_release(producer, headers, headers_pooled);
        ve_tls_header_buf_release(producer, signed_headers, signed_pooled);
        ve_tls_error_set_client(out_error, "build headers failed");
        return -1;
    }
    if (api_key_headers && ve_tls_headers_append(
            producer,
            &signed_headers,
            &signed_len,
            &signed_cap,
            &signed_pooled,
            "x-tls-anonymous-identity",
            api_key) != 0) {
        /* The API key is appended last, so a failed allocation cannot have
         * copied it into the request buffer. */
        ve_tls_secure_zero(signed_headers, signed_len + 1);
        ve_tls_header_buf_release(producer, headers, headers_pooled);
        ve_tls_header_buf_release(producer, signed_headers, signed_pooled);
        ve_tls_error_set_client(out_error, "build headers failed");
        return -1;
    }

    ve_tls_http_request req;
    memset(&req, 0, sizeof(req));
    req.method = "POST";
    req.url = cfg->url;
    req.headers = signed_headers;
    req.body = body;
    req.body_size = body_size;
    req.timeout_ms = cfg->request_timeout_ms > 0 ? cfg->request_timeout_ms : 50000;
    if (request_timeout_cap_ms > 0 && request_timeout_cap_ms < req.timeout_ms) {
        req.timeout_ms = request_timeout_cap_ms;
    }
    req.connect_timeout_ms = cfg->connect_timeout_ms > 0 ? cfg->connect_timeout_ms : 10000;
    req.tls_verify_peer = cfg->tls_verify_peer;
    req.tls_verify_host = cfg->tls_verify_host;
    req.ca_cert_path = cfg->ca_cert_path;
    req.proxy = cfg->proxy;
    req.user_agent = cfg->user_agent;
    req.tcp_keepalive = cfg->tcp_keepalive;
    req.tcp_keepidle = cfg->tcp_keepidle;
    req.tcp_keepintvl = cfg->tcp_keepintvl;
    req.debug_log = api_key && api_key[0] != 0 ? 0 : cfg->http_debug;
    ve_tls_http_response resp;
    ve_tls_http_response_init(&resp);
    resp.transport_kind = VE_TLS_TRANSPORT_GENERIC;
    resp.transport_code = 0;
    resp.transport_retryable = 1;

    /* Debug formatting is part of request preparation. Read the clock after
     * it, immediately before the transport call, so signing/headers/debug
     * time consumes the same absolute retry budget as the HTTP request. */
    ve_tls_http_debug_log_request(&req);
    if (retention_deadline_ms > 0 || retry_budget_deadline_ms > 0) {
        int64_t deadline_now = producer->config.platform.time_ms
            ? producer->config.platform.time_ms()
            : 0;
        int64_t remaining_ms = ve_tls_sender_deadline_remaining(
            retention_deadline_ms, deadline_now);
        if (retention_deadline_ms > 0 && remaining_ms <= 0) {
            ve_tls_sender_set_synthetic_error(
                out_error,
                "RetryRetentionExpired",
                "memory retry retention expired",
                0);
            ve_tls_header_buf_release(producer, headers, headers_pooled);
            ve_tls_header_buf_release(producer, signed_headers, signed_pooled);
            return VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED;
        }
        if (remaining_ms > 0 &&
            (request_timeout_cap_ms <= 0 || remaining_ms < request_timeout_cap_ms)) {
            request_timeout_cap_ms = remaining_ms;
        }
        remaining_ms = ve_tls_sender_deadline_remaining(
            retry_budget_deadline_ms, deadline_now);
        if (retry_budget_deadline_ms > 0 && remaining_ms <= 0) {
            ve_tls_sender_set_synthetic_error(
                out_error,
                "RetryBudgetExceeded",
                "retry budget exhausted",
                1);
            ve_tls_header_buf_release(producer, headers, headers_pooled);
            ve_tls_header_buf_release(producer, signed_headers, signed_pooled);
            return VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET;
        }
        if (producer->config.bound_request_timeout_to_retry_budget &&
            remaining_ms > 0 &&
            (request_timeout_cap_ms <= 0 || remaining_ms < request_timeout_cap_ms)) {
            request_timeout_cap_ms = remaining_ms;
        }
    }
    if (request_timeout_cap_ms > 0 && request_timeout_cap_ms < req.timeout_ms) {
        req.timeout_ms = request_timeout_cap_ms;
    }

    /* This is the only Core event that associates a diagnostic with an
     * actual HTTP attempt. Keep it immediately adjacent to do_request and
     * after the final deadline checks above; provider/budget failures must not
     * fabricate an HTTP start. */
    if (diagnostic_task && producer->delivery_diagnostic) {
        uint64_t attempt_id = atomic_fetch_add_explicit(
            &producer->diagnostic_attempt_counter, 1, memory_order_relaxed) + 1;
        int64_t monotonic_ms = ve_tls_diagnostic_monotonic_ms();
        diagnostic_task->diagnostic_attempt_id = attempt_id;
        diagnostic_task->diagnostic_attempt_monotonic_ms = monotonic_ms;
        diagnostic_task->diagnostic_attempt_elapsed_ms = monotonic_ms >= 0 ? 0 : -1;
        diagnostic_task->diagnostic_queue_wait_ms = -1;
        if (monotonic_ms >= 0 &&
            diagnostic_task->diagnostic_batch_sealed_monotonic_ms > 0 &&
            monotonic_ms >= diagnostic_task->diagnostic_batch_sealed_monotonic_ms) {
            diagnostic_task->diagnostic_queue_wait_ms =
                monotonic_ms - diagnostic_task->diagnostic_batch_sealed_monotonic_ms;
        }
        ve_tls_sender_emit_diagnostic(
            producer,
            VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_STARTED,
            VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
            diagnostic_task,
            NULL,
            raw_body_size,
            body_size,
            -1,
            0);
    }
    if (out_transport_called) {
        *out_transport_called = 1;
    }
    int rc = producer->config.http_client.do_request(&producer->config.http_client, &req, &resp);
    if (diagnostic_task && producer->delivery_diagnostic && diagnostic_task->diagnostic_attempt_id > 0) {
        int64_t finished_ms = ve_tls_diagnostic_monotonic_ms();
        diagnostic_task->diagnostic_attempt_elapsed_ms =
            diagnostic_task->diagnostic_attempt_monotonic_ms >= 0 &&
            finished_ms >= diagnostic_task->diagnostic_attempt_monotonic_ms
                ? finished_ms - diagnostic_task->diagnostic_attempt_monotonic_ms : -1;
    }
    if (api_key_headers && signed_headers) {
        ve_tls_secure_zero(signed_headers, signed_len + 1);
    }
    ve_tls_header_buf_release(producer, headers, headers_pooled);
    ve_tls_header_buf_release(producer, signed_headers, signed_pooled);

    if (rc != 0) {
        ve_tls_http_debug_log_failure(&req, &resp);
        if (out_error) {
            out_error->http_code = -1;
            out_error->transport_kind = resp.transport_kind ? resp.transport_kind : VE_TLS_TRANSPORT_GENERIC;
            out_error->transport_code = resp.transport_code;
            /* Retryability is part of the transport adapter contract, not a
             * CURL-only capability. Deterministic custom-transport failures
             * must remain terminal when the adapter marks them so. */
            out_error->retryable = resp.transport_retryable ? 1 : 0;
            out_error->error_code = resp.error_code ? ve_tls_strdup(resp.error_code) : ve_tls_strdup("ClientError");
            out_error->error_message = resp.error_message ? ve_tls_strdup(resp.error_message) : ve_tls_strdup("http request failed");
            out_error->request_id = resp.request_id ? ve_tls_strdup(resp.request_id) : NULL;
        }
        producer->config.http_client.free_response(&producer->config.http_client, &resp);
        return -1;
    }

    if (out_error) {
        ve_tls_error_set_http(producer, out_error, resp.status_code);
        out_error->transport_kind = resp.transport_kind;
        out_error->transport_code = resp.transport_code;
        out_error->request_id = resp.request_id ? ve_tls_strdup(resp.request_id) : NULL;
        out_error->error_code = resp.error_code ? ve_tls_strdup(resp.error_code) : NULL;
        out_error->error_message = resp.error_message ? ve_tls_strdup(resp.error_message) : NULL;
        ve_tls_error_parse_body_fields(out_error, resp.body, resp.body_size);
        if (resp.status_code != 200) {
            if (!out_error->error_code) {
                out_error->error_code = ve_tls_strdup(
                    (resp.status_code == 401 || resp.status_code == 403)
                        ? "AuthenticationFailed"
                        : "BadResponse");
            }
            if (!out_error->error_message) {
                out_error->error_message = resp.body ? ve_tls_dup_body_limited(resp.body, resp.body_size) : ve_tls_strdup("non-200 response");
            }
        }
        out_error->retryable = ve_tls_is_retryable_http(
            producer,
            out_error->http_code,
            out_error->error_code) ? 1 : 0;
    }
    if (resp.status_code != 200) {
        ve_tls_http_debug_log_failure(&req, &resp);
        producer->config.http_client.free_response(&producer->config.http_client, &resp);
        return -1;
    }

    producer->config.http_client.free_response(&producer->config.http_client, &resp);
    return 0;
}

int ve_tls_sender_step(ve_tls_producer * producer) {
    if (!producer) {
        return 0;
    }
    ve_tls_send_task task;
    ve_tls_key_queue * kq = NULL;
    memset(&task, 0, sizeof(task));

    producer->config.platform.mutex_lock(producer->mutex);
    if ((producer->closing || producer->stop) &&
        ve_tls_key_queue_take_auth_retained_locked(producer, &task) == 0) {
        producer->config.platform.mutex_unlock(producer->mutex);
        ve_tls_sender_release_task(producer, &task);
        return 1;
    }
    int64_t now0 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    if (producer->idle_head &&
        (producer->idle_next_action_ms == 0 || now0 >= producer->idle_next_action_ms)) {
        ve_tls_idle_cleanup(producer);
    }
    ve_tls_delayed_promote_for_shutdown(producer, now0);
    kq = ve_tls_ready_pop(producer);
    if (kq) {
        (void)ve_tls_key_queue_pop_task(kq, &task);
        int closing_memory_task = (producer->closing || producer->stop) &&
            !producer->persistent && task.memory_retry_retained;
        int expired_memory_task = !producer->closing && !producer->stop &&
            !producer->persistent && task.memory_retry_retained &&
            task.memory_retry_deadline_ms > 0 && now0 >= task.memory_retry_deadline_ms;
        int stop_aborted_task = producer->stop && kq->stop_aborted;
        if (closing_memory_task || expired_memory_task ||
            (stop_aborted_task && !producer->persistent)) {
            ve_tls_delivery_diagnostic_reason terminal_reason =
                (closing_memory_task || stop_aborted_task)
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            producer->config.platform.mutex_unlock(producer->mutex);
            ve_tls_sender_report_memory_terminal(producer, &task, terminal_reason, 0);
            ve_tls_sender_release_task(producer, &task);
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_key_queue_finish(producer, kq);
            producer->config.platform.mutex_unlock(producer->mutex);
            if (producer->use_global_env) {
                ve_tls_env_notify(producer);
            }
            return 1;
        }
        if (((producer->closing || producer->stop) && producer->persistent &&
             task.persistent_retry_cycle > 0) ||
            (stop_aborted_task && producer->persistent)) {
            producer->config.platform.mutex_unlock(producer->mutex);
            ve_tls_sender_release_task(producer, &task);
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_key_queue_finish(producer, kq);
            producer->config.platform.mutex_unlock(producer->mutex);
            if (producer->use_global_env) {
                ve_tls_env_notify(producer);
            }
            return 1;
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        goto have_task;
    }
    producer->config.platform.mutex_unlock(producer->mutex);

    ve_tls_send_task inbound;
    memset(&inbound, 0, sizeof(inbound));
    if (ve_tls_sender_pop_send_queue_task(producer, &inbound, 0) == 0) {
        producer->config.platform.mutex_lock(producer->mutex);
        const char * nk = ve_tls_normalize_hash_key(producer, inbound.hash_key);
        if (ve_tls_key_queue_push_task(producer, nk, &inbound) != 0) {
            producer->config.platform.mutex_unlock(producer->mutex);
            ve_tls_metrics_emit(producer, "key_queue_drop", 1, 0);
            ve_tls_error derr;
            memset(&derr, 0, sizeof(derr));
            derr.http_code = -1;
            derr.transport_kind = VE_TLS_TRANSPORT_GENERIC;
            derr.transport_code = 0;
            derr.retryable = 0;
            derr.error_code = ve_tls_strdup("KeyQueueLimitExceeded");
            derr.error_message = ve_tls_strdup("key queue limit exceeded");
            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
            ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, inbound.start_id, inbound.end_id);
            if (cbs.cb) {
                cbs.cb(VE_TLS_DROP_ERROR, inbound.batch_bytes, 0, NULL, derr.error_message, NULL, cbs.cb_param, inbound.start_id, inbound.end_id);
            }
            if (cbs.cb2) {
                cbs.cb2(VE_TLS_DROP_ERROR, inbound.batch_bytes, 0, &derr, NULL, cbs.cb2_param, inbound.start_id, inbound.end_id);
            }
            ve_tls_error_free_fields(&derr);
            ve_tls_sender_release_task(producer, &inbound);
            ve_tls_send_queue_handoff_done(&producer->send_queue);
            ve_tls_sender_notify_send_cond(producer);
        } else {
            ve_tls_send_queue_handoff_done(&producer->send_queue);
            producer->config.platform.cond_signal(producer->send_cond);
            producer->config.platform.mutex_unlock(producer->mutex);
        }
        if (producer->use_global_env) {
            ve_tls_env_notify(producer);
        }
        return 1;
    }
    return 0;

have_task: {
    int resuming_deferred_retry = (task.retry_defer_attempts > 0);
    if (!resuming_deferred_retry) {
        task.delivery_cycle_attempt_count = 0;
    }
    const unsigned char * send_body_data = NULL;
    size_t send_body_size = 0;
    size_t raw_body_size = 0;
    const char * send_compress_type = "none";
    if (ve_tls_sender_resolve_payload(producer, &task, &send_body_data, &send_body_size, &raw_body_size, &send_compress_type) != 0) {
        ve_tls_error err;
        memset(&err, 0, sizeof(err));
        err.http_code = -1;
        err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
        err.transport_code = 0;
        err.retryable = 0;
        err.error_code = ve_tls_strdup("ClientError");
        err.error_message = ve_tls_strdup("invalid send payload");
        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
        ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, task.start_id, task.end_id);
        if (cbs.cb) {
            cbs.cb(VE_TLS_DROP_ERROR, task.batch_bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, task.start_id, task.end_id);
        }
        if (cbs.cb2) {
            cbs.cb2(VE_TLS_DROP_ERROR, task.batch_bytes, 0, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
        }
        ve_tls_error_free_fields(&err);
        ve_tls_sender_release_task(producer, &task);
        producer->config.platform.mutex_lock(producer->mutex);
        ve_tls_key_queue_finish(producer, kq);
        producer->config.platform.mutex_unlock(producer->mutex);
        if (producer->use_global_env) {
            ve_tls_env_notify(producer);
        }
        return 1;
    }

    int rewrite_active = producer->config.rewrite_log_time_on_send && !task.is_raw;
    int has_bps_limit = producer->config.rate_limit_bps > 0 || producer->config.key_rate_limit_bps > 0;
    int32_t attempt = task.retry_defer_attempts;
    int64_t start_time = resuming_deferred_retry
        ? task.retry_defer_start_ms
        : (producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0);
    size_t last_send_body_size = task.last_actual_send_body_size > 0
        ? task.last_actual_send_body_size
        : (rewrite_active ? 0 : send_body_size);
    size_t last_raw_body_size = task.last_actual_raw_body_size > 0
        ? task.last_actual_raw_body_size
        : raw_body_size;
    int transport_attempted_any = resuming_deferred_retry && (task.retry_defer_transport_attempted != 0);
    task.retry_defer_attempts = 0;
    task.retry_defer_start_ms = 0;
    task.retry_defer_transport_attempted = 0;
    ve_tls_error err;
    memset(&err, 0, sizeof(err));
    int sent_ok = 0;
    ve_tls_delivery_diagnostic_reason terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
    int entered_breaker = 0;
    int half_open_guard = 0;
    int local_prepare_rejected = 0;
    int64_t credential_version = 0;
    for (;;) {
        attempt++;
        ve_tls_error_free_fields(&err);
        ve_tls_attempt_payload attempt_payload;
        memset(&attempt_payload, 0, sizeof(attempt_payload));
        ve_tls_rl_byte_lease global_lease;
        memset(&global_lease, 0, sizeof(global_lease));
        size_t charged_key_bytes = 0;
        size_t charged_global_bytes = 0;
        int charged_key_req = 0;
        int charged_global_req = 0;
        if (producer->delivery_diagnostic) {
            task.diagnostic_attempt_id = 0;
            task.diagnostic_attempt_monotonic_ms = -1;
            task.diagnostic_attempt_elapsed_ms = -1;
            task.diagnostic_queue_wait_ms = -1;
        }

        if (!producer->persistent && task.memory_retry_retained &&
            task.memory_retry_deadline_ms > 0 &&
            producer->config.platform.time_ms &&
            producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
            ve_tls_sender_set_synthetic_error(
                &err, "RetryRetentionExpired", "memory retry retention expired", 0);
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            break;
        }

        if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
            producer->config.retry_policy.total_timeout_ms > 0) {
            int64_t budget_now = producer->config.platform.time_ms
                ? producer->config.platform.time_ms()
                : start_time;
            int64_t budget_elapsed = budget_now - start_time;
            if (budget_elapsed < 0) {
                budget_elapsed = 0;
            }
            if (budget_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                break;
            }
        }

        int64_t step_retry_deadline = ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
            producer->config.retry_policy.total_timeout_ms > 0)
            ? ve_tls_sender_deadline_from_duration(
                start_time, producer->config.retry_policy.total_timeout_ms)
            : 0;
        int64_t step_retention_deadline = (!producer->persistent && task.memory_retry_retained &&
            task.memory_retry_deadline_ms > 0)
            ? task.memory_retry_deadline_ms
            : 0;
        int64_t step_wait_deadline = step_retention_deadline;
        if (step_retry_deadline > 0 &&
            (step_wait_deadline <= 0 || step_retry_deadline < step_wait_deadline)) {
            step_wait_deadline = step_retry_deadline;
        }

        int64_t gate_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int64_t next_bk = 0;
        int64_t next_rl = 0;
        int allow_bk = ve_tls_key_breaker_allow(producer, kq, gate_now, &next_bk);
        size_t rl_bytes = send_body_size;
        if (allow_bk && rewrite_active && has_bps_limit) {
            int est_rc = ve_tls_sender_estimate_attempt_wire_size(
                producer, &task, send_body_size, step_retry_deadline, step_retention_deadline, &rl_bytes, &err);
            if (est_rc != 0) {
                if (est_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
                    terminal_reason = (err.error_code && strcmp(err.error_code, "RetryRetentionExpired") == 0)
                        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
                task.delivery_attempt_count++;
                task.delivery_cycle_attempt_count++;
                local_prepare_rejected = 1;
                terminal_reason = (err.error_code && strcmp(err.error_code, "ProducerClosed") == 0)
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                ve_tls_sender_emit_diagnostic(
                    producer, VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason, &task, &err, last_raw_body_size, last_send_body_size, -1, 0);
                break;
            }
            gate_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        }
        int allow_rl = allow_bk
            ? ve_tls_key_rate_limit_reserve(producer, kq, rl_bytes, gate_now, &next_rl)
            : 1;
        if (!allow_bk || !allow_rl) {
            producer->config.platform.mutex_lock(producer->mutex);
            int stopped = producer->stop;
            if (stopped) {
                kq->stop_aborted = 1;
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            if (stopped) {
                if (entered_breaker && half_open_guard) {
                    ve_tls_breaker_release_half_open_guard(producer);
                    entered_breaker = 0;
                    half_open_guard = 0;
                }
                ve_tls_error_free_fields(&err);
                if (!producer->persistent) {
                    ve_tls_sender_report_memory_terminal(
                        producer, &task, VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED, 0);
                }
                ve_tls_sender_release_task(producer, &task);
                producer->config.platform.mutex_lock(producer->mutex);
                ve_tls_key_queue_finish(producer, kq);
                producer->config.platform.mutex_unlock(producer->mutex);
                return 1;
            }
            int64_t next = next_bk > next_rl ? next_bk : next_rl;
            if (next <= 0) {
                next = gate_now + 10;
            }
            if (!producer->persistent && task.memory_retry_retained &&
                task.memory_retry_deadline_ms > 0 &&
                next > task.memory_retry_deadline_ms) {
                next = task.memory_retry_deadline_ms;
            }
            if (attempt > 1 && producer->config.retry_policy.total_timeout_ms > 0) {
                int64_t retry_deadline = ve_tls_sender_deadline_from_duration(
                    start_time, producer->config.retry_policy.total_timeout_ms);
                if (retry_deadline > 0) {
                    if (gate_now >= retry_deadline) {
                        ve_tls_sender_set_synthetic_error(
                            &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                        break;
                    }
                    if (next > retry_deadline) {
                        next = retry_deadline;
                    }
                }
            }
            if (entered_breaker && half_open_guard) {
                ve_tls_breaker_release_half_open_guard(producer);
                entered_breaker = 0;
                half_open_guard = 0;
            }
            if (attempt > 1) {
                task.retry_defer_attempts = attempt - 1;
                task.retry_defer_start_ms = start_time;
                task.retry_defer_transport_attempted = transport_attempted_any ? 1 : 0;
            }
            ve_tls_sender_defer_task(producer, kq, &task, next);
            ve_tls_error_free_fields(&err);
            return 1;
        }
        if (producer->config.key_rate_limit_bps > 0) {
            charged_key_bytes = rl_bytes;
        }
        if (producer->config.key_rate_limit_rps > 0) {
            charged_key_req = 1;
        }

        if (!entered_breaker) {
            int breaker_timed_out = 0;
            for (;;) {
                if (ve_tls_breaker_wait_open_deadline(producer, step_wait_deadline) == VE_TLS_RL_WAIT_DEADLINE) {
                    breaker_timed_out = 1;
                    break;
                }
                if (step_wait_deadline > 0 && producer->config.platform.time_ms &&
                    producer->config.platform.time_ms() >= step_wait_deadline) {
                    breaker_timed_out = 1;
                    break;
                }
                int bo = ve_tls_breaker_try_enter_half_open(producer);
                if (bo == 1) {
                    half_open_guard = 0;
                    entered_breaker = 1;
                    break;
                }
                if (bo == 2) {
                    half_open_guard = 1;
                    entered_breaker = 1;
                    break;
                }
                int64_t step_ms = 10;
                if (step_wait_deadline > 0 && producer->config.platform.time_ms) {
                    int64_t rem = step_wait_deadline - producer->config.platform.time_ms();
                    if (rem <= 0) {
                        breaker_timed_out = 1;
                        break;
                    }
                    if (rem < step_ms) {
                        step_ms = rem;
                    }
                }
                producer->config.platform.sleep_ms(step_ms);
            }
            if (breaker_timed_out) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                int64_t exp_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
                if (step_retention_deadline > 0 && exp_now >= step_retention_deadline) {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                } else {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                }
                break;
            }
        }

        int global_rl_rc = ve_tls_rate_limit_wait_leased_deadline(
            producer, rl_bytes, step_wait_deadline, &global_lease);
        if (global_rl_rc == VE_TLS_RL_WAIT_DEADLINE) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            int64_t exp_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            if (step_retention_deadline > 0 && exp_now >= step_retention_deadline) {
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            } else {
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
            }
            break;
        }
        if (global_rl_rc > 0 && producer->config.rate_limit_bps > 0) {
            charged_global_bytes = rl_bytes;
        }
        if (global_rl_rc > 0 && producer->config.rate_limit_rps > 0) {
            charged_global_req = 1;
        }
        if (!producer->persistent && task.memory_retry_retained &&
            task.memory_retry_deadline_ms > 0 &&
            producer->config.platform.time_ms &&
            producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            ve_tls_sender_set_synthetic_error(
                &err, "RetryRetentionExpired", "memory retry retention expired", 0);
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            break;
        }
        int64_t request_timeout_cap_ms = 0;
        ve_tls_metric_inc_u64(&producer->m_requests_total, 1);
        ve_tls_metrics_emit(producer, "request_attempt", 1, 0);
        int64_t attempt_start = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        if (!task.delivery_started) {
            task.delivery_started = 1;
            task.delivery_start_ms = attempt_start;
        }
        task.delivery_attempt_count++;
        task.delivery_cycle_attempt_count++;
        const char * ak = NULL;
        const char * sk = NULL;
        const char * token = NULL;
        ve_tls_owned_credentials owned_creds;
        if (ve_tls_get_signing_credentials(
                producer, attempt_start, &ak, &sk, &token, &owned_creds,
                &credential_version) != 0) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            ve_tls_error_free_fields(&err);
            err.http_code = -1;
            err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
            err.transport_code = 0;
            err.retryable = 0;
            err.error_code = ve_tls_strdup("CredentialsRefreshFailed");
            err.error_message = ve_tls_strdup("credentials refresh failed");
            break;
        }
        /* A credentials provider may block or refresh the clock. Recheck the
         * retention and retry budget after it returns, immediately before the
         * transport call, so no request starts past either deadline. */
        if (!producer->persistent && task.memory_retry_retained &&
            task.memory_retry_deadline_ms > 0 &&
            producer->config.platform.time_ms &&
            producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            ve_tls_owned_credentials_free(&owned_creds);
            ve_tls_sender_set_synthetic_error(
                &err, "RetryRetentionExpired", "memory retry retention expired", 0);
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            break;
        }
        if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
            producer->config.retry_policy.total_timeout_ms > 0) {
            int64_t cap_now = producer->config.platform.time_ms
                ? producer->config.platform.time_ms()
                : start_time;
            int64_t cap_elapsed = cap_now - start_time;
            if (cap_elapsed < 0) {
                cap_elapsed = 0;
            }
            if (cap_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                ve_tls_owned_credentials_free(&owned_creds);
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                break;
            }
            if (producer->config.bound_request_timeout_to_retry_budget) {
                request_timeout_cap_ms = producer->config.retry_policy.total_timeout_ms - cap_elapsed;
                if (request_timeout_cap_ms <= 0) {
                    ve_tls_sender_refund_charged_limits(
                        producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                        &charged_key_req, &charged_global_req);
                    ve_tls_owned_credentials_free(&owned_creds);
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
            }
        }
        int prep_rc = ve_tls_sender_prepare_attempt_payload(
            producer, &task, send_body_data, send_body_size, raw_body_size,
            send_compress_type, step_retry_deadline, step_retention_deadline, &attempt_payload, &err);
        if (prep_rc != 0) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            ve_tls_owned_credentials_free(&owned_creds);
            if (prep_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
                terminal_reason = (err.error_code && strcmp(err.error_code, "RetryRetentionExpired") == 0)
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                break;
            }
            local_prepare_rejected = 1;
            terminal_reason = (err.error_code && strcmp(err.error_code, "ProducerClosed") == 0)
                ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
            ve_tls_sender_emit_diagnostic(
                producer, VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason, &task, &err, last_raw_body_size, last_send_body_size, -1, 0);
            break;
        }
        if (charged_key_bytes > 0 && attempt_payload.size != charged_key_bytes) {
            int64_t adj_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            ve_tls_key_rate_limit_adjust_bytes(
                producer, kq, charged_key_bytes, attempt_payload.size, adj_now, 0);
            charged_key_bytes = attempt_payload.size;
        }
        if (charged_global_bytes > 0 && attempt_payload.size != charged_global_bytes) {
            ve_tls_rate_limit_adjust_bytes(
                producer, &global_lease, charged_global_bytes, attempt_payload.size, 0);
            charged_global_bytes = attempt_payload.size;
        }
        if (attempt_payload.rewritten && attempt_payload.rewritten_logs > 0) {
            ve_tls_metrics_emit(
                producer, "log_time_rewritten", attempt_payload.rewritten_logs, attempt_payload.max_delay_ms);
        }
        task.diagnostic_attempt_id = 0;
        task.diagnostic_attempt_monotonic_ms = -1;
        task.diagnostic_queue_wait_ms = -1;
        int transport_called = 0;
        int rc = ve_tls_send_put_logs(
            producer,
            ak,
            sk,
            token,
            owned_creds.api_key,
            attempt_payload.compress_type,
            attempt_payload.data,
            attempt_payload.size,
            attempt_payload.raw_size,
            attempt_payload.has_wire_md5 ? attempt_payload.wire_md5 : NULL,
            task.log_count,
            attempt_payload.earliest,
            attempt_payload.latest,
            task.hash_key,
            request_timeout_cap_ms,
            step_retry_deadline,
            step_retention_deadline,
            &task,
            &transport_called,
            &err);
        if (!transport_called) {
            ve_tls_sender_refund_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
            if (rc != 0 &&
                rc != VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET &&
                rc != VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED) {
                local_prepare_rejected = 1;
            }
        } else {
            transport_attempted_any = 1;
            last_send_body_size = attempt_payload.size;
            last_raw_body_size = attempt_payload.raw_size;
            task.last_actual_send_body_size = attempt_payload.size;
            task.last_actual_raw_body_size = attempt_payload.raw_size;
            ve_tls_sender_settle_charged_limits(
                producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                &charged_key_req, &charged_global_req);
        }
        ve_tls_attempt_payload_release(producer, &attempt_payload);
        ve_tls_owned_credentials_free(&owned_creds);
        int64_t attempt_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int64_t attempt_ms = attempt_end - attempt_start;
        if (attempt_ms < 0) {
            attempt_ms = 0;
        }
        int bi = ve_tls_latency_bucket_index(attempt_ms);
        ve_tls_metric_inc_u64(&producer->m_latency_buckets[bi], 1);
        ve_tls_metrics_emit(producer, "request_latency_ms", attempt_ms, err.http_code);
        if (rc == 0) {
            sent_ok = 1;
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            break;
        }
        ve_tls_delivery_diagnostic_reason deadline_reason =
            rc == VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET
                ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET
                : rc == VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
        if (deadline_reason != VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
            terminal_reason = deadline_reason;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            break;
        }
        int64_t now2 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int64_t elapsed = now2 - start_time;
        if (!err.retryable) {
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            break;
        }
        if (producer->config.retry_policy.max_attempts > 0 && attempt >= producer->config.retry_policy.max_attempts) {
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_MAX_ATTEMPTS;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            break;
        }
        if (producer->config.retry_policy.total_timeout_ms > 0 && elapsed >= producer->config.retry_policy.total_timeout_ms) {
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            break;
        }
        if (step_retention_deadline > 0 && now2 >= step_retention_deadline) {
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            ve_tls_sender_set_synthetic_error(
                &err, "RetryRetentionExpired", "memory retry retention expired", 0);
            break;
        }
        ve_tls_sender_emit_diagnostic(
            producer,
            VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
            VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
            &task,
            &err,
            last_raw_body_size,
            last_send_body_size,
            -1,
            0);
        ve_tls_metric_inc_u64(&producer->m_retries_total, 1);
        ve_tls_metrics_emit(producer, "retry", attempt, err.http_code);
        if (ve_tls_sender_wait_retry_backoff(
                producer,
                &task,
                &err,
                attempt,
                start_time,
                now2,
                step_retention_deadline,
                last_raw_body_size,
                last_send_body_size,
                &terminal_reason) != 0) {
            break;
        }
    }
    int64_t total_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    int64_t total_ms = total_end - start_time;
    if (total_ms < 0) {
        total_ms = 0;
    }
    if (!sent_ok &&
        ve_tls_should_retain_auth_failure(producer, &err, credential_version)) {
        /* Retained authentication failures suspend this delivery attempt;
         * they are not terminal batch results. Publishing a failure here and
         * a success after credential rotation violates the single-terminal
         * callback contract. */
        ve_tls_record_send_failure_metrics(producer, &err, total_ms);
        if (entered_breaker && half_open_guard) {
            ve_tls_breaker_release_half_open_guard(producer);
        }
        ve_tls_error_free_fields(&err);
        producer->config.platform.mutex_lock(producer->mutex);
        int retain_rc = ve_tls_key_queue_retain_auth_task_locked(
            producer, kq, &task, credential_version);
        if (retain_rc == 0) {
            memset(&task, 0, sizeof(task));
        }
        producer->config.platform.mutex_unlock(producer->mutex);
        if (retain_rc != 0) {
            ve_tls_sender_release_task(producer, &task);
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_key_queue_finish(producer, kq);
            producer->config.platform.mutex_unlock(producer->mutex);
        }
        if (producer->use_global_env) {
            ve_tls_env_notify(producer);
        }
        return 1;
    }
    if (!sent_ok) {
        int memory_retry = ve_tls_handle_memory_retry_cycle_failure(
            producer,
            kq,
            &task,
            &err,
            total_ms,
            entered_breaker || transport_attempted_any,
            half_open_guard);
        if (memory_retry != 0) {
            if (memory_retry < 0) {
                ve_tls_sender_report_memory_requeue_failure(
                    producer,
                    &task,
                    memory_retry == -2,
                    last_send_body_size,
                    total_ms);
            }
            ve_tls_error_free_fields(&err);
            if (memory_retry < 0) {
                ve_tls_sender_release_task(producer, &task);
                producer->config.platform.mutex_lock(producer->mutex);
                ve_tls_key_queue_finish(producer, kq);
                producer->config.platform.mutex_unlock(producer->mutex);
            }
            if (producer->use_global_env) {
                ve_tls_env_notify(producer);
            }
            return 1;
        }
        if (task.memory_retry_retained && task.memory_retry_deadline_ms > 0 && err.retryable) {
            int64_t terminal_now = producer->config.platform.time_ms
                ? producer->config.platform.time_ms()
                : 0;
            if (terminal_now >= task.memory_retry_deadline_ms) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
            }
        }
        int persistent_retry = ve_tls_handle_persistent_retry_cycle_failure(
            producer,
            kq,
            &task,
            &err,
            total_ms,
            entered_breaker || transport_attempted_any,
            half_open_guard);
        if (persistent_retry != 0) {
            ve_tls_error_free_fields(&err);
            if (persistent_retry < 0) {
                ve_tls_sender_release_task(producer, &task);
                producer->config.platform.mutex_lock(producer->mutex);
                ve_tls_key_queue_finish(producer, kq);
                producer->config.platform.mutex_unlock(producer->mutex);
                if (producer->use_global_env) {
                    ve_tls_env_notify(producer);
                }
            }
            return 1;
        }
    }
    if (sent_ok) {
        ve_tls_metric_inc_u64(&producer->m_bytes_sent_total, last_send_body_size);
        ve_tls_metrics_emit(producer, "send_ok", total_ms, last_send_body_size);
        ve_tls_persistent_on_final_result(producer, VE_TLS_OK, task.start_id, task.end_id);
        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
        if (cbs.cb) {
            cbs.cb(VE_TLS_OK, task.batch_bytes, last_send_body_size, err.request_id, NULL, NULL, cbs.cb_param, task.start_id, task.end_id);
        }
        if (cbs.cb2) {
            cbs.cb2(VE_TLS_OK, task.batch_bytes, last_send_body_size, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
        }
        ve_tls_sender_emit_diagnostic(
            producer,
            VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
            VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
            &task,
            &err,
            last_raw_body_size,
            last_send_body_size,
            -1,
            0);
    } else {
        ve_tls_report_send_failure(
            producer, &task, &err, last_send_body_size, total_ms);
        if (terminal_reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
        }
        ve_tls_sender_emit_diagnostic(
            producer,
            VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
            terminal_reason,
            &task,
            &err,
            last_raw_body_size,
            last_send_body_size,
            -1,
            0);
    }
    int skip_breaker_failure = (!sent_ok && local_prepare_rejected && !transport_attempted_any);
    if (entered_breaker) {
        if (skip_breaker_failure) {
            if (half_open_guard) {
                ve_tls_breaker_release_half_open_guard(producer);
            }
        } else if (half_open_guard) {
            ve_tls_breaker_leave_half_open(producer, sent_ok ? 1 : 0);
        } else {
            ve_tls_breaker_on_final_result(producer, sent_ok ? 1 : 0);
        }
    } else if (!sent_ok && transport_attempted_any) {
        ve_tls_breaker_on_final_result(producer, 0);
    }
    if (!skip_breaker_failure) {
        ve_tls_key_breaker_on_final_result(producer, kq, sent_ok ? 1 : 0);
    }
    ve_tls_error_free_fields(&err);
    ve_tls_sender_release_task(producer, &task);
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_key_queue_finish(producer, kq);
    producer->config.platform.mutex_unlock(producer->mutex);
    if (producer->use_global_env) {
        ve_tls_env_notify(producer);
    }
    return 1;
}
}

static void * ve_tls_sender_main_fast(void * arg) {
    ve_tls_producer * producer = (ve_tls_producer *)arg;
    for (;;) {
        ve_tls_sender_heartbeat_persistent(producer);
        ve_tls_send_task task;
        memset(&task, 0, sizeof(task));
        if (ve_tls_sender_pop_send_queue_task(producer, &task, -1) != 0) {
            ve_tls_sender_thread_cache_clear();
            return NULL;
        }
        (void)__atomic_fetch_add(&producer->fast_inflight, 1, __ATOMIC_RELEASE);
        ve_tls_send_queue_handoff_done(&producer->send_queue);

        const unsigned char * send_body_data = NULL;
        size_t send_body_size = 0;
        size_t raw_body_size = 0;
        const char * send_compress_type = "none";
        if (ve_tls_sender_resolve_payload(producer, &task, &send_body_data, &send_body_size, &raw_body_size, &send_compress_type) != 0) {
            ve_tls_error err;
            memset(&err, 0, sizeof(err));
            err.http_code = -1;
            err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
            err.transport_code = 0;
            err.retryable = 0;
            err.error_code = ve_tls_strdup("ClientError");
            err.error_message = ve_tls_strdup("invalid send payload");
            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
            ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, task.start_id, task.end_id);
            if (cbs.cb) {
                cbs.cb(VE_TLS_DROP_ERROR, task.batch_bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, task.start_id, task.end_id);
            }
            if (cbs.cb2) {
                cbs.cb2(VE_TLS_DROP_ERROR, task.batch_bytes, 0, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
            }
            ve_tls_error_free_fields(&err);
            ve_tls_sender_fast_finish_task(producer, &task);
            continue;
        }

        int rewrite_active = producer->config.rewrite_log_time_on_send && !task.is_raw;
        int32_t attempt;
        int64_t start_time;
        size_t last_send_body_size = task.last_actual_send_body_size > 0
            ? task.last_actual_send_body_size
            : (rewrite_active ? 0 : send_body_size);
        size_t last_raw_body_size = task.last_actual_raw_body_size > 0
            ? task.last_actual_raw_body_size
            : raw_body_size;
        ve_tls_error err;
        memset(&err, 0, sizeof(err));
        int sent_ok;
        ve_tls_delivery_diagnostic_reason terminal_reason;
        int64_t credential_version;
retry_fast_after_auth_update:
        attempt = 0;
        start_time = producer->config.platform.time_ms
            ? producer->config.platform.time_ms()
            : 0;
        sent_ok = 0;
        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
        credential_version = 0;
        for (;;) {
            attempt++;
            ve_tls_error_free_fields(&err);
            ve_tls_attempt_payload attempt_payload;
            memset(&attempt_payload, 0, sizeof(attempt_payload));
            if (producer->delivery_diagnostic) {
                task.diagnostic_attempt_id = 0;
                task.diagnostic_attempt_monotonic_ms = -1;
                task.diagnostic_attempt_elapsed_ms = -1;
                task.diagnostic_queue_wait_ms = -1;
            }
            if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0) {
                int64_t budget_now = producer->config.platform.time_ms
                    ? producer->config.platform.time_ms()
                    : start_time;
                int64_t budget_elapsed = budget_now - start_time;
                if (budget_elapsed < 0) {
                    budget_elapsed = 0;
                }
                if (budget_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
            }
            int64_t fast_retry_deadline = ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0)
                ? ve_tls_sender_deadline_from_duration(
                    start_time, producer->config.retry_policy.total_timeout_ms)
                : 0;
            int64_t request_timeout_cap_ms = 0;
            ve_tls_metric_inc_u64(&producer->m_requests_total, 1);
            ve_tls_metrics_emit(producer, "request_attempt", 1, 0);
            int64_t attempt_start = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            if (!task.delivery_started) {
                task.delivery_started = 1;
                task.delivery_start_ms = attempt_start;
            }
            task.delivery_attempt_count++;
            task.delivery_cycle_attempt_count++;
            const char * ak = NULL;
            const char * sk = NULL;
            const char * token = NULL;
            ve_tls_owned_credentials owned_creds;
            if (ve_tls_get_signing_credentials(
                    producer, attempt_start, &ak, &sk, &token, &owned_creds,
                    &credential_version) != 0) {
                ve_tls_error_free_fields(&err);
                err.http_code = -1;
                err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                err.transport_code = 0;
                err.retryable = 0;
                err.error_code = ve_tls_strdup("CredentialsRefreshFailed");
                err.error_message = ve_tls_strdup("credentials refresh failed");
                break;
            }
            if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0) {
                int64_t cap_now = producer->config.platform.time_ms
                    ? producer->config.platform.time_ms()
                    : start_time;
                int64_t cap_elapsed = cap_now - start_time;
                if (cap_elapsed < 0) {
                    cap_elapsed = 0;
                }
                if (cap_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                    ve_tls_owned_credentials_free(&owned_creds);
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
                if (producer->config.bound_request_timeout_to_retry_budget) {
                    request_timeout_cap_ms = producer->config.retry_policy.total_timeout_ms - cap_elapsed;
                    if (request_timeout_cap_ms <= 0) {
                        ve_tls_owned_credentials_free(&owned_creds);
                        ve_tls_sender_set_synthetic_error(
                            &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                        break;
                    }
                }
            }
            int prep_rc = ve_tls_sender_prepare_attempt_payload(
                producer, &task, send_body_data, send_body_size, raw_body_size,
                send_compress_type, fast_retry_deadline, 0, &attempt_payload, &err);
            if (prep_rc != 0) {
                ve_tls_owned_credentials_free(&owned_creds);
                if (prep_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
                terminal_reason = (err.error_code && strcmp(err.error_code, "ProducerClosed") == 0)
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                ve_tls_sender_emit_diagnostic(
                    producer, VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason, &task, &err, last_raw_body_size, last_send_body_size, -1, 0);
                break;
            }
            if (attempt_payload.rewritten && attempt_payload.rewritten_logs > 0) {
                ve_tls_metrics_emit(
                    producer, "log_time_rewritten", attempt_payload.rewritten_logs, attempt_payload.max_delay_ms);
            }
            task.diagnostic_attempt_id = 0;
            task.diagnostic_attempt_monotonic_ms = -1;
            task.diagnostic_queue_wait_ms = -1;
            int transport_called = 0;
            int rc = ve_tls_send_put_logs(
                producer,
                ak,
                sk,
                token,
                owned_creds.api_key,
                attempt_payload.compress_type,
                attempt_payload.data,
                attempt_payload.size,
                attempt_payload.raw_size,
                attempt_payload.has_wire_md5 ? attempt_payload.wire_md5 : NULL,
                task.log_count,
                attempt_payload.earliest,
                attempt_payload.latest,
                task.hash_key,
                request_timeout_cap_ms,
                fast_retry_deadline,
                0, /* fast_send excludes memory retry retention. */
                &task,
                &transport_called,
                &err);
            if (transport_called) {
                last_send_body_size = attempt_payload.size;
                last_raw_body_size = attempt_payload.raw_size;
                task.last_actual_send_body_size = attempt_payload.size;
                task.last_actual_raw_body_size = attempt_payload.raw_size;
            }
            ve_tls_attempt_payload_release(producer, &attempt_payload);
            ve_tls_owned_credentials_free(&owned_creds);
            int64_t attempt_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t attempt_ms = attempt_end - attempt_start;
            if (attempt_ms < 0) {
                attempt_ms = 0;
            }
            int bi = ve_tls_latency_bucket_index(attempt_ms);
            ve_tls_metric_inc_u64(&producer->m_latency_buckets[bi], 1);
            ve_tls_metrics_emit(producer, "request_latency_ms", attempt_ms, err.http_code);
            if (rc == 0) {
                sent_ok = 1;
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            ve_tls_delivery_diagnostic_reason deadline_reason =
                rc == VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET
                    : rc == VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED
                        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
            if (deadline_reason != VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
                terminal_reason = deadline_reason;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            int64_t now2 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t elapsed = now2 - start_time;
            if (!err.retryable) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            if (producer->config.retry_policy.max_attempts > 0 && attempt >= producer->config.retry_policy.max_attempts) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_MAX_ATTEMPTS;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            if (producer->config.retry_policy.total_timeout_ms > 0 && elapsed >= producer->config.retry_policy.total_timeout_ms) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            ve_tls_metric_inc_u64(&producer->m_retries_total, 1);
            ve_tls_metrics_emit(producer, "retry", attempt, err.http_code);
            if (ve_tls_sender_wait_retry_backoff(
                    producer,
                    &task,
                    &err,
                    attempt,
                    start_time,
                    now2,
                    0,
                    last_raw_body_size,
                    last_send_body_size,
                    &terminal_reason) != 0) {
                break;
            }
        }
        int64_t total_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int64_t total_ms = total_end - start_time;
        if (total_ms < 0) {
            total_ms = 0;
        }
        if (!sent_ok &&
            ve_tls_should_retain_auth_failure(
                producer, &err, credential_version)) {
            ve_tls_record_send_failure_metrics(producer, &err, total_ms);
            if (ve_tls_wait_for_static_credentials_update(
                    producer, credential_version)) {
                ve_tls_error_free_fields(&err);
                goto retry_fast_after_auth_update;
            }
            ve_tls_error_free_fields(&err);
            ve_tls_sender_fast_finish_task(producer, &task);
            continue;
        }
        if (sent_ok) {
            ve_tls_metric_inc_u64(&producer->m_bytes_sent_total, last_send_body_size);
            ve_tls_metrics_emit(producer, "send_ok", total_ms, last_send_body_size);
            ve_tls_persistent_on_final_result(producer, VE_TLS_OK, task.start_id, task.end_id);
            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
            if (cbs.cb) {
                cbs.cb(VE_TLS_OK, task.batch_bytes, last_send_body_size, err.request_id, NULL, NULL, cbs.cb_param, task.start_id, task.end_id);
            }
            if (cbs.cb2) {
                cbs.cb2(VE_TLS_OK, task.batch_bytes, last_send_body_size, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
                VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
        } else {
            ve_tls_report_send_failure(
                producer, &task, &err, last_send_body_size, total_ms);
            if (terminal_reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
        }
        ve_tls_error_free_fields(&err);
        ve_tls_sender_fast_finish_task(producer, &task);
    }
}

void * ve_tls_sender_main(void * arg) {
    ve_tls_producer * producer = (ve_tls_producer *)arg;
    if (producer && producer->fast_send) {
        return ve_tls_sender_main_fast(arg);
    }
    for (;;) {
        ve_tls_sender_heartbeat_persistent(producer);
        ve_tls_send_task task;
        ve_tls_key_queue * kq = NULL;
next_task:
        memset(&task, 0, sizeof(task));
        kq = NULL;
        producer->config.platform.mutex_lock(producer->mutex);
        for (;;) {
            int64_t now0 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t next_heartbeat_ms = producer->persistent
                ? atomic_load_explicit(&producer->persistent->next_heartbeat_ms, memory_order_relaxed)
                : 0;
            int wait_sendq_ms = 0;
            if (producer->idle_head &&
                (producer->idle_next_action_ms == 0 || now0 >= producer->idle_next_action_ms)) {
                ve_tls_idle_cleanup(producer);
            }
            ve_tls_delayed_promote_for_shutdown(producer, now0);
            kq = ve_tls_ready_pop(producer);
            if (kq) {
                (void)ve_tls_key_queue_pop_task(kq, &task);
                int closing_memory_task = (producer->closing || producer->stop) &&
                    !producer->persistent && task.memory_retry_retained;
                int expired_memory_task = !producer->closing && !producer->stop &&
                    !producer->persistent && task.memory_retry_retained &&
                    task.memory_retry_deadline_ms > 0 && now0 >= task.memory_retry_deadline_ms;
                int stop_aborted_task = producer->stop && kq->stop_aborted;
                if (closing_memory_task || expired_memory_task ||
                    (stop_aborted_task && !producer->persistent)) {
                    ve_tls_delivery_diagnostic_reason terminal_reason =
                        (closing_memory_task || stop_aborted_task)
                            ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                            : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                    producer->config.platform.mutex_unlock(producer->mutex);
                    ve_tls_sender_report_memory_terminal(producer, &task, terminal_reason, 0);
                    ve_tls_sender_release_task(producer, &task);
                    producer->config.platform.mutex_lock(producer->mutex);
                    ve_tls_key_queue_finish(producer, kq);
                    producer->config.platform.mutex_unlock(producer->mutex);
                    goto next_task;
                }
                if (((producer->closing || producer->stop) && producer->persistent &&
                     task.persistent_retry_cycle > 0) ||
                    (stop_aborted_task && producer->persistent)) {
                    producer->config.platform.mutex_unlock(producer->mutex);
                    ve_tls_sender_release_task(producer, &task);
                    producer->config.platform.mutex_lock(producer->mutex);
                    ve_tls_key_queue_finish(producer, kq);
                    producer->config.platform.mutex_unlock(producer->mutex);
                    goto next_task;
                }
                break;
            }
            uint64_t sendq_wake_seq = atomic_load_explicit(&producer->send_queue.wake_seq, memory_order_acquire);
            uint64_t send_cond_seq_before = producer->send_cond_seq;
            if (!producer->delayed_head && !producer->stop) {
                wait_sendq_ms = -1;
                if (producer->persistent &&
                    producer->persistent->heartbeat_interval_ms > 0 &&
                    next_heartbeat_ms > 0 &&
                    now0 > 0) {
                    wait_sendq_ms = (int)(next_heartbeat_ms - now0);
                    if (wait_sendq_ms < 1) {
                        wait_sendq_ms = 1;
                    }
                }
                if (producer->idle_head && producer->idle_next_action_ms > 0 && now0 > 0) {
                    int64_t idle_wait = producer->idle_next_action_ms - now0;
                    if (idle_wait < 1) {
                        idle_wait = 1;
                    }
                    if (idle_wait > INT32_MAX) {
                        idle_wait = INT32_MAX;
                    }
                    if (wait_sendq_ms < 0 || (int)idle_wait < wait_sendq_ms) {
                        wait_sendq_ms = (int)idle_wait;
                    }
                }
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            ve_tls_send_task inbound;
            memset(&inbound, 0, sizeof(inbound));
            if (ve_tls_sender_pop_send_queue_task_waked(producer, &inbound, wait_sendq_ms, sendq_wake_seq) == 0) {
                producer->config.platform.mutex_lock(producer->mutex);
                const char * nk = ve_tls_normalize_hash_key(producer, inbound.hash_key);
                if (ve_tls_key_queue_push_task(producer, nk, &inbound) != 0) {
                    producer->config.platform.mutex_unlock(producer->mutex);
                    ve_tls_metrics_emit(producer, "key_queue_drop", 1, 0);
                    ve_tls_error derr;
                    memset(&derr, 0, sizeof(derr));
                    derr.http_code = -1;
                    derr.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                    derr.transport_code = 0;
                    derr.retryable = 0;
                    derr.error_code = ve_tls_strdup("KeyQueueLimitExceeded");
                    derr.error_message = ve_tls_strdup("key queue limit exceeded");
                    ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                    ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, inbound.start_id, inbound.end_id);
                    if (cbs.cb) {
                        cbs.cb(VE_TLS_DROP_ERROR, inbound.batch_bytes, 0, NULL, derr.error_message, NULL, cbs.cb_param, inbound.start_id, inbound.end_id);
                    }
                    if (cbs.cb2) {
                        cbs.cb2(VE_TLS_DROP_ERROR, inbound.batch_bytes, 0, &derr, NULL, cbs.cb2_param, inbound.start_id, inbound.end_id);
                    }
                    ve_tls_error_free_fields(&derr);
                    ve_tls_sender_release_task(producer, &inbound);
                    ve_tls_send_queue_handoff_done(&producer->send_queue);
                    ve_tls_sender_notify_send_cond(producer);
                } else {
                    ve_tls_send_queue_handoff_done(&producer->send_queue);
                    producer->send_cond_seq++;
                    producer->config.platform.cond_signal(producer->send_cond);
                    producer->config.platform.mutex_unlock(producer->mutex);
                }
                producer->config.platform.mutex_lock(producer->mutex);
                continue;
            }
            ve_tls_sender_heartbeat_persistent(producer);
            producer->config.platform.mutex_lock(producer->mutex);
            /* close may have signaled while heartbeat ran without this mutex.
               Revisit shutdown-promotable work before sleeping on its old deadline. */
            if (ve_tls_delayed_has_shutdown_promotable_locked(producer)) {
                continue;
            }
            if (producer->stop && !producer->ready_head) {
                int pending = 0;
                if (producer->key_buckets) {
                    for (size_t bi = 0; bi < producer->key_bucket_count; bi++) {
                        for (ve_tls_key_queue * q = producer->key_buckets[bi]; q; q = q->hnext) {
                            if (q->count > 0 || q->inflight > 0) {
                                pending = 1;
                                break;
                            }
                        }
                        if (pending) {
                            break;
                        }
                    }
                }
                producer->config.platform.mutex_unlock(producer->mutex);
                ve_tls_send_task tail;
                memset(&tail, 0, sizeof(tail));
                int have_sendq = (ve_tls_sender_pop_send_queue_task(producer, &tail, 0) == 0);
                if (have_sendq) {
                    producer->config.platform.mutex_lock(producer->mutex);
                    const char * nk = ve_tls_normalize_hash_key(producer, tail.hash_key);
                    if (ve_tls_key_queue_push_task(producer, nk, &tail) != 0) {
                        producer->config.platform.mutex_unlock(producer->mutex);
                        ve_tls_metrics_emit(producer, "key_queue_drop", 1, 0);
                        ve_tls_error derr;
                        memset(&derr, 0, sizeof(derr));
                        derr.http_code = -1;
                        derr.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                        derr.transport_code = 0;
                        derr.retryable = 0;
                        derr.error_code = ve_tls_strdup("KeyQueueLimitExceeded");
                        derr.error_message = ve_tls_strdup("key queue limit exceeded");
                        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                        ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, tail.start_id, tail.end_id);
                        if (cbs.cb) {
                            cbs.cb(VE_TLS_DROP_ERROR, tail.batch_bytes, 0, NULL, derr.error_message, NULL, cbs.cb_param, tail.start_id, tail.end_id);
                        }
                        if (cbs.cb2) {
                            cbs.cb2(VE_TLS_DROP_ERROR, tail.batch_bytes, 0, &derr, NULL, cbs.cb2_param, tail.start_id, tail.end_id);
                        }
                        ve_tls_error_free_fields(&derr);
                        ve_tls_sender_release_task(producer, &tail);
                        ve_tls_send_queue_handoff_done(&producer->send_queue);
                        ve_tls_sender_notify_send_cond(producer);
                    } else {
                        ve_tls_send_queue_handoff_done(&producer->send_queue);
                        producer->send_cond_seq++;
                        producer->config.platform.cond_signal(producer->send_cond);
                        producer->config.platform.mutex_unlock(producer->mutex);
                    }
                    producer->config.platform.mutex_lock(producer->mutex);
                    continue;
                }
                producer->config.platform.mutex_lock(producer->mutex);
                if (!pending) {
                    producer->config.platform.mutex_unlock(producer->mutex);
                    ve_tls_sender_thread_cache_clear();
                    return NULL;
                }
            }
            int64_t now1 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            if (producer->idle_head &&
                (producer->idle_next_action_ms == 0 || now1 >= producer->idle_next_action_ms)) {
                ve_tls_idle_cleanup(producer);
            }
            if (!producer->delayed_head) {
                if (producer->stop) {
                    (void)producer->config.platform.cond_timedwait_ms(producer->send_cond, producer->mutex, 100);
                }
                continue;
            }
            if (producer->send_cond_seq != send_cond_seq_before || producer->ready_head != NULL) {
                continue;
            }
            int64_t deadline = producer->delayed_head->next_ready_ms;
            if (producer->idle_head &&
                producer->idle_next_action_ms > 0 &&
                producer->idle_next_action_ms < deadline) {
                deadline = producer->idle_next_action_ms;
            }
            int64_t wait_ms = deadline - now1;
            if (wait_ms < 1) {
                wait_ms = 1;
            }
            (void)producer->config.platform.cond_timedwait_ms(producer->send_cond, producer->mutex, wait_ms);
        }
        producer->config.platform.mutex_unlock(producer->mutex);

        int resuming_deferred_retry = (task.retry_defer_attempts > 0);
        if (!resuming_deferred_retry) {
            task.delivery_cycle_attempt_count = 0;
        }
        const unsigned char * send_body_data = NULL;
        size_t send_body_size = 0;
        size_t raw_body_size = 0;
        const char * send_compress_type = "none";
        if (ve_tls_sender_resolve_payload(producer, &task, &send_body_data, &send_body_size, &raw_body_size, &send_compress_type) != 0) {
            ve_tls_error err;
            memset(&err, 0, sizeof(err));
            err.http_code = -1;
            err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
            err.transport_code = 0;
            err.retryable = 0;
            err.error_code = ve_tls_strdup("ClientError");
            err.error_message = ve_tls_strdup("invalid send payload");
            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
            ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, task.start_id, task.end_id);
            if (cbs.cb) {
                cbs.cb(VE_TLS_DROP_ERROR, task.batch_bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, task.start_id, task.end_id);
            }
            if (cbs.cb2) {
                cbs.cb2(VE_TLS_DROP_ERROR, task.batch_bytes, 0, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
            }
            ve_tls_error_free_fields(&err);
            ve_tls_sender_release_task(producer, &task);
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_key_queue_finish(producer, kq);
            producer->config.platform.mutex_unlock(producer->mutex);
            continue;
        }

        int32_t init_attempt = task.retry_defer_attempts;
        int64_t init_start_time = task.retry_defer_start_ms;
        int init_transport_attempted = task.retry_defer_transport_attempted != 0;
        int init_resuming = resuming_deferred_retry;
        task.retry_defer_attempts = 0;
        task.retry_defer_start_ms = 0;
        task.retry_defer_transport_attempted = 0;
        int rewrite_active = producer->config.rewrite_log_time_on_send && !task.is_raw;
        int32_t attempt;
        int64_t start_time;
        size_t last_send_body_size = task.last_actual_send_body_size > 0
            ? task.last_actual_send_body_size
            : (rewrite_active ? 0 : send_body_size);
        size_t last_raw_body_size = task.last_actual_raw_body_size > 0
            ? task.last_actual_raw_body_size
            : raw_body_size;
        ve_tls_error err;
        memset(&err, 0, sizeof(err));
        int sent_ok;
        int entered_breaker;
        int half_open_guard;
        int transport_attempted_any;
        int local_prepare_rejected;
        ve_tls_delivery_diagnostic_reason terminal_reason;
        int64_t credential_version;
        int has_bps_limit = producer->config.rate_limit_bps > 0 || producer->config.key_rate_limit_bps > 0;
retry_keyed_after_auth_update:
        if (init_resuming) {
            attempt = init_attempt;
            start_time = init_start_time;
            transport_attempted_any = init_transport_attempted;
            init_resuming = 0;
            init_attempt = 0;
            init_start_time = 0;
            init_transport_attempted = 0;
        } else {
            attempt = 0;
            start_time = producer->config.platform.time_ms
                ? producer->config.platform.time_ms()
                : 0;
            transport_attempted_any = 0;
        }
        last_send_body_size = task.last_actual_send_body_size > 0
            ? task.last_actual_send_body_size
            : (rewrite_active ? 0 : send_body_size);
        last_raw_body_size = task.last_actual_raw_body_size > 0
            ? task.last_actual_raw_body_size
            : raw_body_size;
        sent_ok = 0;
        entered_breaker = 0;
        half_open_guard = 0;
        local_prepare_rejected = 0;
        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
        credential_version = 0;
        for (;;) {
            attempt++;
            ve_tls_error_free_fields(&err);
            ve_tls_attempt_payload attempt_payload;
            memset(&attempt_payload, 0, sizeof(attempt_payload));
            ve_tls_rl_byte_lease global_lease;
            memset(&global_lease, 0, sizeof(global_lease));
            size_t charged_key_bytes = 0;
            size_t charged_global_bytes = 0;
            int charged_key_req = 0;
            int charged_global_req = 0;
            if (producer->delivery_diagnostic) {
                task.diagnostic_attempt_id = 0;
                task.diagnostic_attempt_monotonic_ms = -1;
                task.diagnostic_attempt_elapsed_ms = -1;
                task.diagnostic_queue_wait_ms = -1;
            }

            if (!producer->persistent && task.memory_retry_retained &&
                task.memory_retry_deadline_ms > 0 &&
                producer->config.platform.time_ms &&
                producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                break;
            }

            if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0) {
                int64_t budget_now = producer->config.platform.time_ms
                    ? producer->config.platform.time_ms()
                    : start_time;
                int64_t budget_elapsed = budget_now - start_time;
                if (budget_elapsed < 0) {
                    budget_elapsed = 0;
                }
                if (budget_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
            }

            int64_t main_retry_deadline = ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0)
                ? ve_tls_sender_deadline_from_duration(
                    start_time, producer->config.retry_policy.total_timeout_ms)
                : 0;
            int64_t main_retention_deadline = (!producer->persistent && task.memory_retry_retained &&
                task.memory_retry_deadline_ms > 0)
                ? task.memory_retry_deadline_ms
                : 0;
            int64_t main_wait_deadline = main_retention_deadline;
            if (main_retry_deadline > 0 &&
                (main_wait_deadline <= 0 || main_retry_deadline < main_wait_deadline)) {
                main_wait_deadline = main_retry_deadline;
            }

            int64_t gate_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t next_bk = 0;
            int64_t next_rl = 0;
            int allow_bk = ve_tls_key_breaker_allow(producer, kq, gate_now, &next_bk);
            size_t rl_bytes = send_body_size;
            if (allow_bk && rewrite_active && has_bps_limit) {
                int est_rc = ve_tls_sender_estimate_attempt_wire_size(
                    producer, &task, send_body_size, main_retry_deadline, main_retention_deadline, &rl_bytes, &err);
                if (est_rc != 0) {
                    if (est_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
                        terminal_reason = (err.error_code && strcmp(err.error_code, "RetryRetentionExpired") == 0)
                            ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                            : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                        break;
                    }
                    task.delivery_attempt_count++;
                    task.delivery_cycle_attempt_count++;
                    local_prepare_rejected = 1;
                    terminal_reason = (err.error_code && strcmp(err.error_code, "ProducerClosed") == 0)
                        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                    ve_tls_sender_emit_diagnostic(
                        producer, VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                        terminal_reason, &task, &err, last_raw_body_size, last_send_body_size, -1, 0);
                    break;
                }
                gate_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            }
            int allow_rl = allow_bk
                ? ve_tls_key_rate_limit_reserve(producer, kq, rl_bytes, gate_now, &next_rl)
                : 1;
            if (!allow_bk || !allow_rl) {
                producer->config.platform.mutex_lock(producer->mutex);
                int stopped = producer->stop;
                if (stopped) {
                    kq->stop_aborted = 1;
                }
                producer->config.platform.mutex_unlock(producer->mutex);
                if (stopped) {
                    if (entered_breaker && half_open_guard) {
                        ve_tls_breaker_release_half_open_guard(producer);
                        entered_breaker = 0;
                        half_open_guard = 0;
                    }
                    ve_tls_error_free_fields(&err);
                    if (!producer->persistent) {
                        ve_tls_sender_report_memory_terminal(
                            producer, &task, VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED, 0);
                    }
                    ve_tls_sender_release_task(producer, &task);
                    producer->config.platform.mutex_lock(producer->mutex);
                    ve_tls_key_queue_finish(producer, kq);
                    producer->config.platform.mutex_unlock(producer->mutex);
                    goto next_task;
                }
                int64_t next = next_bk > next_rl ? next_bk : next_rl;
                if (next <= 0) {
                    next = gate_now + 10;
                }
                if (!producer->persistent && task.memory_retry_retained &&
                    task.memory_retry_deadline_ms > 0 &&
                    next > task.memory_retry_deadline_ms) {
                    next = task.memory_retry_deadline_ms;
                }
                if (attempt > 1 && producer->config.retry_policy.total_timeout_ms > 0) {
                    int64_t retry_deadline = ve_tls_sender_deadline_from_duration(
                        start_time, producer->config.retry_policy.total_timeout_ms);
                    if (retry_deadline > 0) {
                        if (gate_now >= retry_deadline) {
                            ve_tls_sender_set_synthetic_error(
                                &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                            terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                            break;
                        }
                        if (next > retry_deadline) {
                            next = retry_deadline;
                        }
                    }
                }
                if (entered_breaker && half_open_guard) {
                    ve_tls_breaker_release_half_open_guard(producer);
                    entered_breaker = 0;
                    half_open_guard = 0;
                }
                if (attempt > 1) {
                    task.retry_defer_attempts = attempt - 1;
                    task.retry_defer_start_ms = start_time;
                    task.retry_defer_transport_attempted = transport_attempted_any ? 1 : 0;
                }
                ve_tls_sender_defer_task(producer, kq, &task, next);
                ve_tls_error_free_fields(&err);
                goto next_task;
            }
            if (producer->config.key_rate_limit_bps > 0) {
                charged_key_bytes = rl_bytes;
            }
            if (producer->config.key_rate_limit_rps > 0) {
                charged_key_req = 1;
            }

            if (!entered_breaker) {
                int breaker_timed_out = 0;
                for (;;) {
                    if (ve_tls_breaker_wait_open_deadline(producer, main_wait_deadline) == VE_TLS_RL_WAIT_DEADLINE) {
                        breaker_timed_out = 1;
                        break;
                    }
                    if (main_wait_deadline > 0 && producer->config.platform.time_ms &&
                        producer->config.platform.time_ms() >= main_wait_deadline) {
                        breaker_timed_out = 1;
                        break;
                    }
                    int bo = ve_tls_breaker_try_enter_half_open(producer);
                    if (bo == 1) {
                        half_open_guard = 0;
                        entered_breaker = 1;
                        break;
                    }
                    if (bo == 2) {
                        half_open_guard = 1;
                        entered_breaker = 1;
                        break;
                    }
                    int64_t step_ms = 10;
                    if (main_wait_deadline > 0 && producer->config.platform.time_ms) {
                        int64_t rem = main_wait_deadline - producer->config.platform.time_ms();
                        if (rem <= 0) {
                            breaker_timed_out = 1;
                            break;
                        }
                        if (rem < step_ms) {
                            step_ms = rem;
                        }
                    }
                    producer->config.platform.sleep_ms(step_ms);
                }
                if (breaker_timed_out) {
                    ve_tls_sender_refund_charged_limits(
                        producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                        &charged_key_req, &charged_global_req);
                    int64_t exp_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
                    if (main_retention_deadline > 0 && exp_now >= main_retention_deadline) {
                        ve_tls_sender_set_synthetic_error(
                            &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                    } else {
                        ve_tls_sender_set_synthetic_error(
                            &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    }
                    break;
                }
            }

            int global_rl_rc = ve_tls_rate_limit_wait_leased_deadline(
                producer, rl_bytes, main_wait_deadline, &global_lease);
            if (global_rl_rc == VE_TLS_RL_WAIT_DEADLINE) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                int64_t exp_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
                if (main_retention_deadline > 0 && exp_now >= main_retention_deadline) {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                } else {
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                }
                break;
            }
            if (global_rl_rc > 0 && producer->config.rate_limit_bps > 0) {
                charged_global_bytes = rl_bytes;
            }
            if (global_rl_rc > 0 && producer->config.rate_limit_rps > 0) {
                charged_global_req = 1;
            }
            if (!producer->persistent && task.memory_retry_retained &&
                task.memory_retry_deadline_ms > 0 &&
                producer->config.platform.time_ms &&
                producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                break;
            }
            int64_t request_timeout_cap_ms = 0;
            ve_tls_metric_inc_u64(&producer->m_requests_total, 1);
            ve_tls_metrics_emit(producer, "request_attempt", 1, 0);
            int64_t attempt_start = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            if (!task.delivery_started) {
                task.delivery_started = 1;
                task.delivery_start_ms = attempt_start;
            }
            task.delivery_attempt_count++;
            task.delivery_cycle_attempt_count++;
            const char * ak = NULL;
            const char * sk = NULL;
            const char * token = NULL;
            ve_tls_owned_credentials owned_creds;
            if (ve_tls_get_signing_credentials(
                    producer, attempt_start, &ak, &sk, &token, &owned_creds,
                    &credential_version) != 0) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                ve_tls_error_free_fields(&err);
                err.http_code = -1;
                err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                err.transport_code = 0;
                err.retryable = 0;
                err.error_code = ve_tls_strdup("CredentialsRefreshFailed");
                err.error_message = ve_tls_strdup("credentials refresh failed");
                break;
            }
            if (!producer->persistent && task.memory_retry_retained &&
                task.memory_retry_deadline_ms > 0 &&
                producer->config.platform.time_ms &&
                producer->config.platform.time_ms() >= task.memory_retry_deadline_ms) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                ve_tls_owned_credentials_free(&owned_creds);
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                break;
            }
            if ((attempt > 1 || producer->config.bound_request_timeout_to_retry_budget) &&
                producer->config.retry_policy.total_timeout_ms > 0) {
                int64_t cap_now = producer->config.platform.time_ms
                    ? producer->config.platform.time_ms()
                    : start_time;
                int64_t cap_elapsed = cap_now - start_time;
                if (cap_elapsed < 0) {
                    cap_elapsed = 0;
                }
                if (cap_elapsed >= producer->config.retry_policy.total_timeout_ms) {
                    ve_tls_sender_refund_charged_limits(
                        producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                        &charged_key_req, &charged_global_req);
                    ve_tls_owned_credentials_free(&owned_creds);
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
                if (producer->config.bound_request_timeout_to_retry_budget) {
                    request_timeout_cap_ms = producer->config.retry_policy.total_timeout_ms - cap_elapsed;
                    if (request_timeout_cap_ms <= 0) {
                        ve_tls_sender_refund_charged_limits(
                            producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                            &charged_key_req, &charged_global_req);
                        ve_tls_owned_credentials_free(&owned_creds);
                        ve_tls_sender_set_synthetic_error(
                            &err, "RetryBudgetExceeded", "retry budget exhausted", 1);
                        terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                        break;
                    }
                }
            }
            int prep_rc = ve_tls_sender_prepare_attempt_payload(
                producer, &task, send_body_data, send_body_size, raw_body_size,
                send_compress_type, main_retry_deadline, main_retention_deadline, &attempt_payload, &err);
            if (prep_rc != 0) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                ve_tls_owned_credentials_free(&owned_creds);
                if (prep_rc == VE_TLS_SCRATCH_WAIT_DEADLINE) {
                    terminal_reason = (err.error_code && strcmp(err.error_code, "RetryRetentionExpired") == 0)
                        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                    break;
                }
                local_prepare_rejected = 1;
                terminal_reason = (err.error_code && strcmp(err.error_code, "ProducerClosed") == 0)
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_CLOSED
                    : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                ve_tls_sender_emit_diagnostic(
                    producer, VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason, &task, &err, last_raw_body_size, last_send_body_size, -1, 0);
                break;
            }
            if (charged_key_bytes > 0 && attempt_payload.size != charged_key_bytes) {
                int64_t adj_now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
                ve_tls_key_rate_limit_adjust_bytes(
                    producer, kq, charged_key_bytes, attempt_payload.size, adj_now, 0);
                charged_key_bytes = attempt_payload.size;
            }
            if (charged_global_bytes > 0 && attempt_payload.size != charged_global_bytes) {
                ve_tls_rate_limit_adjust_bytes(
                    producer, &global_lease, charged_global_bytes, attempt_payload.size, 0);
                charged_global_bytes = attempt_payload.size;
            }
            if (attempt_payload.rewritten && attempt_payload.rewritten_logs > 0) {
                ve_tls_metrics_emit(
                    producer, "log_time_rewritten", attempt_payload.rewritten_logs, attempt_payload.max_delay_ms);
            }
            task.diagnostic_attempt_id = 0;
            task.diagnostic_attempt_monotonic_ms = -1;
            task.diagnostic_queue_wait_ms = -1;
            int transport_called = 0;
            int rc = ve_tls_send_put_logs(
                producer,
                ak,
                sk,
                token,
                owned_creds.api_key,
                attempt_payload.compress_type,
                attempt_payload.data,
                attempt_payload.size,
                attempt_payload.raw_size,
                attempt_payload.has_wire_md5 ? attempt_payload.wire_md5 : NULL,
                task.log_count,
                attempt_payload.earliest,
                attempt_payload.latest,
                task.hash_key,
                request_timeout_cap_ms,
                main_retry_deadline,
                main_retention_deadline,
                &task,
                &transport_called,
                &err);
            if (!transport_called) {
                ve_tls_sender_refund_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
                if (rc != 0 &&
                    rc != VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET &&
                    rc != VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED) {
                    local_prepare_rejected = 1;
                }
            } else {
                transport_attempted_any = 1;
                last_send_body_size = attempt_payload.size;
                last_raw_body_size = attempt_payload.raw_size;
                task.last_actual_send_body_size = attempt_payload.size;
                task.last_actual_raw_body_size = attempt_payload.raw_size;
                ve_tls_sender_settle_charged_limits(
                    producer, kq, &global_lease, &charged_key_bytes, &charged_global_bytes,
                    &charged_key_req, &charged_global_req);
            }
            ve_tls_attempt_payload_release(producer, &attempt_payload);
            ve_tls_owned_credentials_free(&owned_creds);
            int64_t attempt_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t attempt_ms = attempt_end - attempt_start;
            if (attempt_ms < 0) {
                attempt_ms = 0;
            }
            int bi = ve_tls_latency_bucket_index(attempt_ms);
            ve_tls_metric_inc_u64(&producer->m_latency_buckets[bi], 1);
            ve_tls_metrics_emit(producer, "request_latency_ms", attempt_ms, err.http_code);
            if (rc == 0) {
                sent_ok = 1;
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            ve_tls_delivery_diagnostic_reason deadline_reason =
                rc == VE_TLS_SEND_PUT_LOGS_RC_RETRY_BUDGET
                    ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET
                    : rc == VE_TLS_SEND_PUT_LOGS_RC_RETENTION_EXPIRED
                        ? VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED
                        : VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
            if (deadline_reason != VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
                terminal_reason = deadline_reason;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            int64_t now2 = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t elapsed = now2 - start_time;
            if (!err.retryable) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            if (producer->config.retry_policy.max_attempts > 0 && attempt >= producer->config.retry_policy.max_attempts) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_MAX_ATTEMPTS;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            if (producer->config.retry_policy.total_timeout_ms > 0 && elapsed >= producer->config.retry_policy.total_timeout_ms) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETRY_BUDGET;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                break;
            }
            if (main_retention_deadline > 0 && now2 >= main_retention_deadline) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                ve_tls_sender_emit_diagnostic(
                    producer,
                    VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                    terminal_reason,
                    &task,
                    &err,
                    last_raw_body_size,
                    last_send_body_size,
                    -1,
                    0);
                ve_tls_sender_set_synthetic_error(
                    &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                break;
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_ATTEMPT_FINISHED,
                VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
            ve_tls_metric_inc_u64(&producer->m_retries_total, 1);
            ve_tls_metrics_emit(producer, "retry", attempt, err.http_code);
            if (ve_tls_sender_wait_retry_backoff(
                    producer,
                    &task,
                    &err,
                    attempt,
                    start_time,
                    now2,
                    main_retention_deadline,
                    last_raw_body_size,
                    last_send_body_size,
                    &terminal_reason) != 0) {
                break;
            }
        }
        int64_t total_end = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int64_t total_ms = total_end - start_time;
        if (total_ms < 0) {
            total_ms = 0;
        }
        if (!sent_ok &&
            ve_tls_should_retain_auth_failure(
                producer, &err, credential_version)) {
            ve_tls_record_send_failure_metrics(producer, &err, total_ms);
            if (entered_breaker && half_open_guard) {
                ve_tls_breaker_release_half_open_guard(producer);
            }
            if (ve_tls_wait_for_static_credentials_update(
                    producer, credential_version)) {
                ve_tls_error_free_fields(&err);
                goto retry_keyed_after_auth_update;
            }
            ve_tls_error_free_fields(&err);
            ve_tls_sender_release_task(producer, &task);
            producer->config.platform.mutex_lock(producer->mutex);
            ve_tls_key_queue_finish(producer, kq);
            producer->config.platform.mutex_unlock(producer->mutex);
            goto next_task;
        }
        if (!sent_ok) {
            int memory_retry = ve_tls_handle_memory_retry_cycle_failure(
                producer,
                kq,
                &task,
                &err,
                total_ms,
                entered_breaker || transport_attempted_any,
                half_open_guard);
            if (memory_retry != 0) {
                if (memory_retry < 0) {
                    ve_tls_sender_report_memory_requeue_failure(
                        producer,
                        &task,
                        memory_retry == -2,
                        last_send_body_size,
                        total_ms);
                }
                ve_tls_error_free_fields(&err);
                if (memory_retry < 0) {
                    ve_tls_sender_release_task(producer, &task);
                    producer->config.platform.mutex_lock(producer->mutex);
                    ve_tls_key_queue_finish(producer, kq);
                    producer->config.platform.mutex_unlock(producer->mutex);
                }
                goto next_task;
            }
            if (task.memory_retry_retained && task.memory_retry_deadline_ms > 0 && err.retryable) {
                int64_t terminal_now = producer->config.platform.time_ms
                    ? producer->config.platform.time_ms()
                    : 0;
                if (terminal_now >= task.memory_retry_deadline_ms) {
                    terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_RETENTION_EXPIRED;
                    ve_tls_sender_set_synthetic_error(
                        &err, "RetryRetentionExpired", "memory retry retention expired", 0);
                }
            }
            int persistent_retry = ve_tls_handle_persistent_retry_cycle_failure(
                producer,
                kq,
                &task,
                &err,
                total_ms,
                entered_breaker || transport_attempted_any,
                half_open_guard);
            if (persistent_retry != 0) {
                ve_tls_error_free_fields(&err);
                if (persistent_retry < 0) {
                    ve_tls_sender_release_task(producer, &task);
                    producer->config.platform.mutex_lock(producer->mutex);
                    ve_tls_key_queue_finish(producer, kq);
                    producer->config.platform.mutex_unlock(producer->mutex);
                }
                goto next_task;
            }
        }
        if (sent_ok) {
            ve_tls_metric_inc_u64(&producer->m_bytes_sent_total, last_send_body_size);
            ve_tls_metrics_emit(producer, "send_ok", total_ms, last_send_body_size);
            ve_tls_persistent_on_final_result(producer, VE_TLS_OK, task.start_id, task.end_id);
            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
            if (cbs.cb) {
                cbs.cb(VE_TLS_OK, task.batch_bytes, last_send_body_size, err.request_id, NULL, NULL, cbs.cb_param, task.start_id, task.end_id);
            }
            if (cbs.cb2) {
                cbs.cb2(VE_TLS_OK, task.batch_bytes, last_send_body_size, &err, NULL, cbs.cb2_param, task.start_id, task.end_id);
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
                VE_TLS_DELIVERY_DIAGNOSTIC_REASON_SUCCESS,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
        } else {
            ve_tls_report_send_failure(
                producer, &task, &err, last_send_body_size, total_ms);
            if (terminal_reason == VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE) {
                terminal_reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NON_RETRYABLE;
            }
            ve_tls_sender_emit_diagnostic(
                producer,
                VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_TERMINAL,
                terminal_reason,
                &task,
                &err,
                last_raw_body_size,
                last_send_body_size,
                -1,
                0);
        }
        int skip_breaker_failure = (!sent_ok && local_prepare_rejected && !transport_attempted_any);
        if (entered_breaker) {
            if (skip_breaker_failure) {
                if (half_open_guard) {
                    ve_tls_breaker_release_half_open_guard(producer);
                }
            } else if (half_open_guard) {
                ve_tls_breaker_leave_half_open(producer, sent_ok ? 1 : 0);
            } else {
                ve_tls_breaker_on_final_result(producer, sent_ok ? 1 : 0);
            }
        } else if (!sent_ok && transport_attempted_any) {
            ve_tls_breaker_on_final_result(producer, 0);
        }
        if (!skip_breaker_failure) {
            ve_tls_key_breaker_on_final_result(producer, kq, sent_ok ? 1 : 0);
        }
        ve_tls_error_free_fields(&err);
        ve_tls_sender_release_task(producer, &task);
        producer->config.platform.mutex_lock(producer->mutex);
        ve_tls_key_queue_finish(producer, kq);
        producer->config.platform.mutex_unlock(producer->mutex);
    }
}
