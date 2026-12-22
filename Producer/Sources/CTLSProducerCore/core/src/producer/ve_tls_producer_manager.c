#include "ve_tls_producer_internal.h"
#include "ve_tls_persistent.h"
#include "ve_tls_alloc.h"
#include "ve_tls_pb_validation.h"
#include "ve_tls_hash.h"

#include <assert.h>

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define VE_TLS_SMALL_PAYLOAD_NO_COMPRESS_THRESHOLD 256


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

static void ve_tls_manager_emit_batch_sealed(
    ve_tls_producer * producer,
    ve_tls_send_task * task
) {
    if (!producer || !task || !producer->delivery_diagnostic) {
        return;
    }
    task->diagnostic_batch_sealed_monotonic_ms = ve_tls_diagnostic_monotonic_ms();
    task->diagnostic_attempt_id = 0;
    task->diagnostic_attempt_monotonic_ms = -1;
    task->diagnostic_attempt_elapsed_ms = -1;
    task->diagnostic_queue_wait_ms = -1;

    ve_tls_delivery_diagnostic diagnostic;
    memset(&diagnostic, 0, sizeof(diagnostic));
    diagnostic.event = VE_TLS_DELIVERY_DIAGNOSTIC_BATCH_SEALED;
    diagnostic.reason = VE_TLS_DELIVERY_DIAGNOSTIC_REASON_NONE;
    diagnostic.start_id = task->start_id;
    diagnostic.end_id = task->end_id;
    diagnostic.attempt_count = task->delivery_attempt_count;
    diagnostic.cycle_attempt_count = task->delivery_cycle_attempt_count;
    diagnostic.elapsed_ms = -1;
    diagnostic.delay_ms = -1;
    diagnostic.log_count = task->log_count;
    diagnostic.raw_bytes = task->raw_body_size > 0 ? task->raw_body_size : task->body_size;
    diagnostic.compressed_bytes = task->precompressed_size;
    diagnostic.http_code = 0;
    diagnostic.transport_code = 0;
    diagnostic.retryable = 0;
    diagnostic.attempt_id = 0;
    diagnostic.attempt_elapsed_ms = -1;
    diagnostic.queue_wait_ms = -1;
    diagnostic.disposition = VE_TLS_DELIVERY_DIAGNOSTIC_DISPOSITION_UNKNOWN;
    diagnostic.metadata_version = VE_TLS_DELIVERY_DIAGNOSTIC_METADATA_VERSION_1;
    diagnostic.metadata_size = (uint32_t)sizeof(diagnostic);
    ve_tls_diagnostic_emit(producer, &diagnostic);
}

static void ve_tls_manager_heartbeat_persistent(ve_tls_producer * producer) {
    if (producer && producer->persistent) {
        (void)ve_tls_persistent_heartbeat_if_due(producer->persistent, 0);
        /* The checkpoint operation takes the WAL guard when a save is due.
           Routine builder wakeups do not need to queue behind an append. */
        int rc = ve_tls_persistent_checkpoint_if_due(producer->persistent);
        if (rc != 0) ve_tls_metrics_emit(producer, "persistent_checkpoint_save_failed", 0, 0);
    }
}

static void ve_tls_manager_drop_item(ve_tls_producer * producer, size_t bytes, int64_t id, const char * code, const char * message) {
    ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
    ve_tls_error err;
    memset(&err, 0, sizeof(err));
    err.http_code = -1;
    err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
    err.transport_code = 0;
    err.retryable = 0;
    err.error_code = (code && code[0] != 0) ? ve_tls_strdup(code) : ve_tls_strdup("ClientError");
    err.error_message = (message && message[0] != 0) ? ve_tls_strdup(message) : ve_tls_strdup("drop");
    ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, id, id);
    if (cbs.cb) {
        cbs.cb(VE_TLS_DROP_ERROR, bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, id, id);
    }
    if (cbs.cb2) {
        cbs.cb2(VE_TLS_DROP_ERROR, bytes, 0, &err, NULL, cbs.cb2_param, id, id);
    }
    ve_tls_error_free_fields(&err);
}

static void ve_tls_manager_drop_range(ve_tls_producer * producer, size_t bytes, int64_t start_id, int64_t end_id, const char * code, const char * message) {
    ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
    ve_tls_error err;
    memset(&err, 0, sizeof(err));
    err.http_code = -1;
    err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
    err.transport_code = 0;
    err.retryable = 0;
    err.error_code = (code && code[0] != 0) ? ve_tls_strdup(code) : ve_tls_strdup("ClientError");
    err.error_message = (message && message[0] != 0) ? ve_tls_strdup(message) : ve_tls_strdup("drop");
    ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, start_id, end_id);
    if (cbs.cb) {
        cbs.cb(VE_TLS_DROP_ERROR, bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, start_id, end_id);
    }
    if (cbs.cb2) {
        cbs.cb2(VE_TLS_DROP_ERROR, bytes, 0, &err, NULL, cbs.cb2_param, start_id, end_id);
    }
    ve_tls_error_free_fields(&err);
}

static int ve_tls_is_none_compress_type(const char * compress_type) {
    return (!compress_type || compress_type[0] == 0 || strcasecmp(compress_type, "none") == 0);
}

static int ve_tls_is_supported_codec(const char * compress_type) {
    if (!compress_type) {
        return 0;
    }
    return (strcasecmp(compress_type, "lz4") == 0 || strcasecmp(compress_type, "zlib") == 0);
}

int ve_tls_should_skip_compress(const char * compress_type, size_t body_size) {
    if (ve_tls_is_none_compress_type(compress_type)) {
        return 1;
    }
    if (ve_tls_is_supported_codec(compress_type) && body_size <= VE_TLS_SMALL_PAYLOAD_NO_COMPRESS_THRESHOLD) {
        return 1;
    }
    return 0;
}

size_t ve_tls_compress_scratch_bound(size_t body_size) {
    size_t extra = body_size / 8 + 4096;
    if (body_size > (size_t)-1 - extra) {
        return (size_t)-1;
    }
    return body_size + extra;
}

enum { VE_TLS_PREPARE_INTEGRITY_FAILED = -2 };

#if defined(VE_TLS_PB_TEST_HOOKS)
void (*ve_tls_test_after_compress)(ve_tls_send_task * task);
#endif

static int ve_tls_manager_prepare_send_task(ve_tls_producer * producer, ve_tls_send_task * t, const char ** err_code, const char ** err_msg) {
    *err_code = "ClientError";
    *err_msg = "drop";
    assert(t->has_raw_body_crc32);
    size_t send_size = t->body_size;
    const char * compress_type = producer->config.compress_type ? producer->config.compress_type : "none";
    if (producer->config.rewrite_log_time_on_send && !t->is_raw) {
        if (ve_tls_wal_crc32(t->body, t->body_size) != t->raw_body_crc32) {
            ve_tls_metrics_emit(producer, "pb_batch_crc_mismatch", t->start_id, t->end_id);
            return VE_TLS_PREPARE_INTEGRITY_FAILED;
        }
        /* Defer raw and compressed size limit checks to sender after post-rewrite
         * length and compression are known (rewriting can shrink payloads, e.g.
         * when TimeNs is stripped or varint length decreases). */
        ve_tls_md5(t->body, t->body_size, t->wire_md5);
        t->has_wire_md5 = 1;
        return 0;
    }
    if (!ve_tls_should_skip_compress(compress_type, t->body_size)) {
        size_t scratch = ve_tls_compress_scratch_bound(t->body_size);
        if (!producer->persistent) {
            /* Preserve the memory-mode fast path. The arena itself reuses
             * these buffers, so holding a second compression pool is unnecessary. */
            size_t cap = scratch < 64 * 1024 ? scratch : 64 * 1024;
            unsigned char * buffer = ve_tls_payload_malloc(cap);
            if (buffer) {
                size_t compressed_size = 0;
                if (ve_tls_compress_apply_to_buffer(compress_type, t->body, t->body_size,
                        buffer, cap, &compressed_size) == 0 && compressed_size > 0) {
                    t->precompressed = buffer;
                    t->precompressed_size = compressed_size;
                } else {
                    ve_tls_payload_free(buffer);
                }
            }
        }
        if (!t->precompressed) {
            int scratch_rc = -1;
            if (scratch != SIZE_MAX) {
                scratch_rc = producer->persistent
                    ? ve_tls_producer_reserve_wal_scratch(producer, scratch)
                    : ve_tls_producer_reserve_scratch_bytes(producer, scratch);
            }
            if (scratch_rc != 0) {
                /* The complete WAL body is already within the send budget. */
                if (producer->persistent) goto lock_wire;
                *err_code = scratch_rc == -2 ? "ProducerClosed" : scratch_rc == -3 ? "BufferFullTimeout" : "BufferFull";
                *err_msg = "buffer budget exceeded before compression";
                return -1;
            }
            ve_tls_bytes compressed = {0};
            int rc = ve_tls_compress_apply_payload(compress_type, t->body, t->body_size, &compressed);
            if (rc != 0 || !compressed.data || compressed.size == 0) {
                ve_tls_payload_free(compressed.data);
                ve_tls_producer_release_scratch_bytes(producer, scratch);
                *err_msg = rc == -1 ? "compress failed" : "unsupported compress_type";
                return -1;
            }
            t->precompressed = compressed.data;
            t->precompressed_size = compressed.size;
            /* Carry the codec reservation until the send queue takes ownership. */
            t->scratch_held += scratch;
            t->scratch_owner = producer;
        }
#if defined(VE_TLS_PB_TEST_HOOKS)
        if (ve_tls_test_after_compress) ve_tls_test_after_compress(t);
#endif
        if (ve_tls_wal_crc32(t->body, t->body_size) != t->raw_body_crc32) {
            ve_tls_metrics_emit(producer, "pb_compress_source_changed", t->start_id, t->end_id);
            return VE_TLS_PREPARE_INTEGRITY_FAILED;
        }
        send_size = t->precompressed_size;
    }

lock_wire:
    if (producer->config.agg_strategy == 1 && producer->config.agg_max_compressed_bytes_per_request > 0 &&
        send_size > (size_t)producer->config.agg_max_compressed_bytes_per_request) {
        *err_code = "PayloadTooLarge";
        *err_msg = "payload too large after compression";
        return -1;
    }
    ve_tls_md5(t->precompressed ? t->precompressed : t->body, send_size, t->wire_md5);
    if (!t->precompressed && ve_tls_wal_crc32(t->body, t->body_size) != t->raw_body_crc32) {
        ve_tls_metrics_emit(producer, "pb_batch_crc_mismatch", t->start_id, t->end_id);
        return VE_TLS_PREPARE_INTEGRITY_FAILED;
    }
    t->has_wire_md5 = 1;
    return 0;
}

static void ve_tls_manager_release_task_key_slot(ve_tls_producer * producer, ve_tls_send_task * t) {
    if (!producer || !t || !t->key_slot_reserved) {
        return;
    }
    const char * nk_rb = ve_tls_normalize_hash_key(producer, t->hash_key);
    producer->config.platform.mutex_lock(producer->mutex);
    ve_tls_key_queue_unreserve(producer, nk_rb);
    producer->config.platform.mutex_unlock(producer->mutex);
    t->key_slot_reserved = 0;
}

static int ve_tls_manager_push_send_task(ve_tls_producer * producer, ve_tls_send_task * t) {
    if (!producer || !t || !t->body || t->body_size == 0) {
        ve_tls_manager_release_task_key_slot(producer, t);
        return -1;
    }
    ve_tls_metric_inc_u64(&producer->m_batches_built_total, 1);
    if (!producer->fast_send && !t->key_slot_reserved) {
        producer->config.platform.mutex_lock(producer->mutex);
        const char * nk = ve_tls_normalize_hash_key(producer, t->hash_key);
        int reserve_ok = (ve_tls_key_queue_reserve(producer, nk) == 0);
        producer->config.platform.mutex_unlock(producer->mutex);
        if (!reserve_ok) {
            ve_tls_metrics_emit(producer, "key_queue_drop", 1, 0);
            ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "KeyQueueLimitExceeded", "key queue limit exceeded");
            ve_tls_send_task_free(t);
            return -1;
        }
        t->key_slot_reserved = 1;
    }
    int wait_ms = 0;
    if (producer->persistent) {
        /* WAL capacity is the admission limit for durable records. */
        wait_ms = -1;
    } else if (producer->config.send_queue_full_policy == VE_TLS_SEND_QUEUE_FULL_BLOCK) {
        wait_ms = producer->config.send_queue_block_timeout_ms;
        if (wait_ms == 0) {
            wait_ms = -1;
        }
    } else if (producer->config.send_queue_full_policy == VE_TLS_SEND_QUEUE_FULL_DROP_SAMPLED) {
        int32_t n = producer->config.send_queue_sample_every_n;
        if (n < 1) {
            n = 1;
        }
        if (n == 1 || (t->end_id % n) == 0) {
            wait_ms = producer->config.send_queue_block_timeout_ms;
            if (wait_ms == 0) {
                wait_ms = -1;
            }
        } else {
            wait_ms = 0;
        }
    }
    int reserve_rc = ve_tls_producer_swap_scratch_to_send_task_bytes(producer, t);
    if (reserve_rc != 0) {
        if (reserve_rc == -3) {
            ve_tls_metrics_emit(producer, "send_budget_timeout_drop", 1, 0);
            ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "BufferFullTimeout", "buffer budget wait timeout");
        } else if (reserve_rc == -2) {
            ve_tls_metrics_emit(producer, "send_budget_stop_drop", 1, 0);
            ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "ProducerClosed", "producer closed while waiting for buffer budget");
        } else {
            ve_tls_metrics_emit(producer, "send_budget_drop", 1, 0);
            ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "BufferFull", "buffer budget exceeded");
        }
        ve_tls_manager_release_task_key_slot(producer, t);
        ve_tls_send_task_free(t);
        return -1;
    }
    int push_rc = ve_tls_send_queue_push(&producer->send_queue, t, wait_ms);
    if (push_rc != 0) {
        ve_tls_producer_release_send_queue_task_bytes(producer, t);
        if (push_rc == -2) {
            ve_tls_metrics_emit(producer, "send_queue_timeout_drop", 1, 0);
            ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "SendQueueTimeout", "send queue push timeout");
        } else {
            int stopped = 0;
            if (producer->send_queue.platform && producer->send_queue.mutex) {
                producer->send_queue.platform->mutex_lock(producer->send_queue.mutex);
                stopped = producer->send_queue.stop ? 1 : 0;
                producer->send_queue.platform->mutex_unlock(producer->send_queue.mutex);
            }
            if (stopped) {
                ve_tls_metrics_emit(producer, "send_queue_stop_drop", 1, 0);
                ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "SendQueueStopped", "send queue stopped");
            } else {
                ve_tls_metrics_emit(producer, "send_queue_drop", 1, 0);
                ve_tls_manager_drop_range(producer, t->batch_bytes, t->start_id, t->end_id, "SendQueueFull", "send queue full");
            }
        }
        ve_tls_manager_release_task_key_slot(producer, t);
        ve_tls_send_task_free(t);
        return -1;
    }
    if (!producer->fast_send) {
        producer->config.platform.mutex_lock(producer->mutex);
        producer->send_cond_seq++;
        producer->config.platform.cond_broadcast(producer->send_cond);
        producer->config.platform.mutex_unlock(producer->mutex);
    }
    if (producer->use_global_env) {
        ve_tls_env_notify(producer);
    }
    return 0;
}

/* Leave integrity failures with the caller so it can rebuild from WAL. */
static int ve_tls_manager_submit_valid(ve_tls_producer * p, ve_tls_send_task * task) {
    const char * code = NULL, * message = NULL;
    ve_tls_manager_emit_batch_sealed(p, task);
    int rc = ve_tls_manager_prepare_send_task(p, task, &code, &message);
    if (rc == VE_TLS_PREPARE_INTEGRITY_FAILED) return rc;
    if (rc == 0) return ve_tls_manager_push_send_task(p, task);
    ve_tls_manager_drop_range(p, task->batch_bytes, task->start_id, task->end_id, code, message);
    ve_tls_manager_release_task_key_slot(p, task);
    ve_tls_send_task_free(task);
    return -1;
}

typedef struct {
    ve_tls_producer *producer;
    const char *hash_key;
    size_t credit;
    int raw;
} ve_tls_pb_rebuild;

static void ve_tls_rebuild_one(ve_tls_pb_rebuild *batch, ve_tls_persistent_record *record) {
    ve_tls_producer *p = batch->producer;
    int64_t id = record->log_id;
    const unsigned char *payload = record->payload;
    size_t size = record->payload_size, bad = 0;
    if (record->recovery_crc != VE_TLS_RECOVERY_CRC_OK) {
        ve_tls_metrics_emit(p, "pb_wal_record_invalid", id, 0);
        ve_tls_manager_drop_item(p, size, id, "InvalidProtobuf", "invalid WAL record retained");
        return; /* Continue to healthy neighbors. No individual or range ACK. */
    }
    if (strcmp(ve_tls_normalize_hash_key(p, record->hash_key), batch->hash_key) != 0) {
        ve_tls_manager_drop_item(p, size, id, "WalRecordMismatch", "WAL routing key mismatch, record retained");
        return;
    }
    if (!(batch->raw ? ve_tls_pb_validate_batch(payload, size, -1, &bad)
                     : ve_tls_pb_validate_entry(payload, size, &bad))) {
        ve_tls_metrics_emit(p, "pb_wal_record_invalid", id, (int64_t)bad);
        ve_tls_manager_drop_item(p, size, id, "InvalidProtobuf", "invalid WAL record retained");
        return; /* Continue to healthy neighbors. No individual or range ACK. */
    }
    if (ve_tls_wal_crc32(payload, size) != record->payload_crc32) {
        ve_tls_metrics_emit(p, "pb_wal_record_invalid", id, 0);
        ve_tls_manager_drop_item(p, size, id, "PayloadIntegrityFailed", "WAL payload changed after read");
        return;
    }
    ve_tls_send_task one = {0};
    if (batch->raw) {
        one.body = record->payload;
        record->payload = NULL;
        one.body_size = one.raw_body_size = one.batch_bytes = size;
        one.raw_body_crc32 = record->payload_crc32;
        one.has_raw_body_crc32 = 1;
        one.is_raw = 1;
        one.hash_key = record->hash_key;
        record->hash_key = NULL;
        one.log_count = 1; /* A Raw WAL admission owns one ID, even for multiple logs. */
        one.earliest = one.latest = record->raw_time_ms;
        one.start_id = one.end_id = id;
    } else {
        unsigned char *rewritten = NULL;
        int64_t now = p->config.platform.time_ms ? p->config.platform.time_ms() : 0;
        if (id <= p->persistent->recovered_max_log_id && p->config.persistent_max_log_delay_ms > 0 &&
            record->enqueue_time_ms > 0 && now > record->enqueue_time_ms &&
            now - record->enqueue_time_ms > p->config.persistent_max_log_delay_ms &&
            p->config.persistent_expired_log_policy == VE_TLS_PEXPIRED_REWRITE) {
            size_t rewritten_size;
            int rc = ve_tls_log_payload_rewrite_time(payload, size, now, &rewritten, &rewritten_size);
            if (rc == -1) goto allocation_failed;
            if (rc == 0) { payload = rewritten; size = rewritten_size; }
        }
        int64_t timestamp = ve_tls_log_payload_time_ms(payload, size);
        ve_tls_log_group_builder entry = {
            .norm_key = record->hash_key, .logs = (unsigned char *)payload, .logs_len = size,
            .logs_crc = rewritten ? ve_tls_wal_crc32_update(UINT32_MAX, payload, size)
                                  : record->payload_crc32 ^ UINT32_MAX,
            .log_count = 1, .start_id = id, .end_id = id, .earliest = timestamp, .latest = timestamp
        };
        /* Independent copy encoder, never reuses the rejected aggregate's bytes. */
        int rc = ve_tls_builder_to_send_task(p, &entry, &one);
        ve_tls_payload_free(rewritten);
        if (rc != 0) goto allocation_failed;
        if (one.integrity_failed) {
            ve_tls_metrics_emit(p, "pb_batch_crc_mismatch", id, id);
            ve_tls_manager_drop_item(p, size, id, "PayloadIntegrityFailed", "rebuilt WAL payload changed");
            ve_tls_send_task_free(&one);
            return;
        }
        if (!ve_tls_pb_validate_batch(one.body, one.body_size, 1, &bad)) {
            ve_tls_manager_drop_item(p, size, id, "InvalidProtobuf", "rebuilt WAL envelope invalid, record retained");
            ve_tls_send_task_free(&one);
            return;
        }
    }
    /* Reuse the rejected body's reservation first; reserve only the extra
     * bytes required by the separate envelopes. No full WAL batch copy. */
    size_t used = batch->credit < one.body_size ? batch->credit : one.body_size;
    if (one.body_size > used && ve_tls_producer_reserve_wal_scratch(p, one.body_size - used) != 0) {
        ve_tls_manager_drop_item(p, size, id, "BufferFull", "WAL rebuild has no send budget, record retained");
        ve_tls_send_task_free(&one);
        return;
    }
    batch->credit -= used;
    one.scratch_owner = p;
    one.scratch_held = one.body_size;
    int rc = ve_tls_manager_submit_valid(p, &one);
    if (rc == 0) {
        ve_tls_metrics_emit(p, "pb_wal_rebuild_succeeded", 1, id);
    } else if (rc == VE_TLS_PREPARE_INTEGRITY_FAILED) {
        ve_tls_manager_drop_item(p, size, id, "PayloadIntegrityFailed", "rebuilt WAL payload changed before send");
        ve_tls_send_task_free(&one);
    }
    return;

allocation_failed:
    ve_tls_manager_drop_item(p, size, id, "MemoryAllocFailed", "unable to rebuild WAL record, record retained");
}

static void ve_tls_manager_validate_and_submit(ve_tls_producer *p, ve_tls_send_task *task,
    const ve_tls_wal_span *first_span, const ve_tls_log_group_builder *builder) {
    int raw = !builder;
    size_t count = raw ? 1 : builder->wal_count;
    int64_t first_id = task->start_id, last_id = task->end_id;
    int known_range = !p->persistent || (first_id > 0 && last_id >= first_id &&
        (uint64_t)(last_id - first_id) + 1 == count);
    int count_matches = raw || (task->log_count > 0 &&
        (!p->persistent || (size_t)task->log_count == count));
    size_t bad = 0;
    int valid = ve_tls_pb_validate_batch(task->body, task->body_size, raw ? -1 : task->log_count, &bad);
    if (task->integrity_failed) {
        ve_tls_metrics_emit(p, "pb_batch_crc_mismatch", first_id, last_id);
    }
    if (!valid || !known_range || !count_matches) {
        ve_tls_metrics_emit(p, "pb_batch_invalid", first_id, (int64_t)(valid ? task->body_size : bad));
    } else if (!task->integrity_failed) {
        if (ve_tls_manager_submit_valid(p, task) != VE_TLS_PREPARE_INTEGRITY_FAILED) return;
        task->integrity_failed = 1;
    }
    if (!p->persistent) {
        ve_tls_metric_inc_u64(&p->m_logs_dropped_total, task->log_count > 0 ? (uint64_t)task->log_count : 1);
        ve_tls_metric_inc_u64(&p->m_bytes_dropped_total, task->batch_bytes);
        ve_tls_manager_drop_range(p, task->batch_bytes, task->start_id, task->end_id,
            task->integrity_failed ? "PayloadIntegrityFailed" : "InvalidProtobuf",
            task->integrity_failed ? "protobuf payload changed before enqueue" : "invalid protobuf before compression");
        ve_tls_manager_release_task_key_slot(p, task);
        ve_tls_send_task_free(task);
        return;
    }
    char *key = task->hash_key;
    int batch_slot_reserved = task->key_slot_reserved;
    task->key_slot_reserved = 0;
    ve_tls_pb_rebuild batch = {
        .producer = p, .hash_key = ve_tls_normalize_hash_key(p, key),
        .credit = task->scratch_held, .raw = raw
    };
    task->hash_key = NULL;
    task->scratch_owner = NULL;
    task->scratch_held = 0;
    ve_tls_send_task_free(task);
    if (known_range) {
        for (size_t i = 0; i < count; ++i) {
            int64_t id = first_id + (int64_t)i;
            const ve_tls_wal_span *span = i == 0 ? first_span : &builder->wal_more[i - 1];
            ve_tls_persistent_record record = {0};
            int rc = ve_tls_persistent_reread_record(p->persistent, span, id, &record);
            if (rc == VE_TLS_PERSISTENT_RECOVER_IO_ERROR)
                rc = ve_tls_persistent_reread_record(p->persistent, span, id, &record);
            if (rc == 1) ve_tls_rebuild_one(&batch, &record);
            if (rc < 0) {
                ve_tls_metrics_emit(p, "pb_wal_reread_failed", id, rc);
                ve_tls_manager_drop_item(p, span->size, id, "WalRereadFailed", "unable to verify original WAL frame, record retained");
            }
            ve_tls_persistent_record_free(&record);
        }
    } else {
        ve_tls_manager_drop_range(p, 0, first_id, last_id, "WalRecordMismatch", "WAL batch identity mismatch, records retained");
    }
    if (batch_slot_reserved) {
        p->config.platform.mutex_lock(p->mutex);
        ve_tls_key_queue_unreserve(p, batch.hash_key);
        p->config.platform.mutex_unlock(p->mutex);
    }
    ve_tls_producer_release_scratch_bytes(p, batch.credit);
    ve_tls_free(key);
}

static int ve_tls_manager_requeue_item(ve_tls_producer * producer, const ve_tls_log_item * item) {
    if (!producer || !item || !item->data || item->size == 0) {
        return -1;
    }
    producer->config.platform.mutex_lock(producer->mutex);
    int rc = ve_tls_queue_push(producer, item->data, item->size, item->id, item->time_ms, item->time_ns, item->has_time_ns, item->hash_key);
    if (rc == 0) {
        producer->flush_requested = 1;
        producer->config.platform.cond_signal(producer->cond);
    }
    producer->config.platform.mutex_unlock(producer->mutex);
    return rc;
}

static void * ve_tls_worker_main_builder(void * arg) {
    ve_tls_producer * producer = (ve_tls_producer *)arg;
    for (;;) {
        ve_tls_manager_heartbeat_persistent(producer);
        producer->config.platform.mutex_lock(producer->mutex);
        int have_any_builder = (producer->default_builder && producer->default_builder->log_count > 0) ? 1 : 0;
        int have_ingress = producer->ingress_queue_count > 0 ? 1 : 0;
        for (size_t i = 0; i < producer->key_bucket_count && !have_any_builder; i++) {
            for (ve_tls_key_queue * q = producer->key_buckets[i]; q; q = q->hnext) {
                if (q->builder && q->builder->log_count > 0) {
                    have_any_builder = 1;
                    break;
                }
            }
        }
        if (!producer->stop && producer->queue_count == 0 && producer->ingress_queue_count == 0 && !producer->flush_requested && !producer->sealed_head && !have_any_builder) {
            int64_t due = producer->persistent ?
                atomic_load_explicit(&producer->persistent->next_checkpoint_ms, memory_order_acquire) : 0;
            if (due != 0) {
                int64_t wait_ms = due - producer->config.platform.time_ms();
                if (wait_ms > 0) producer->config.platform.cond_timedwait_ms(producer->cond, producer->mutex, wait_ms);
            } else {
                producer->config.platform.cond_wait(producer->cond, producer->mutex);
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            continue;
        }
        if (!producer->stop && producer->queue_count == 0 && producer->ingress_queue_count == 0 && !producer->flush_requested && !producer->sealed_head && have_any_builder) {
            int64_t now_wait = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
            int64_t wait_ms = 0;
            int have_deadline = 0;
            int64_t pkg_timeout = producer->config.flush_interval_ms;
            if (pkg_timeout > 0) {
                if (producer->default_builder && producer->default_builder->log_count > 0 && producer->default_builder->first_append_ms > 0) {
                    wait_ms = producer->default_builder->first_append_ms + pkg_timeout - now_wait;
                    have_deadline = 1;
                }
                for (size_t i = 0; i < producer->key_bucket_count; i++) {
                    for (ve_tls_key_queue * q = producer->key_buckets[i]; q; q = q->hnext) {
                        if (!q->builder || q->builder->log_count == 0 || q->builder->first_append_ms <= 0) {
                            continue;
                        }
                        int64_t key_wait_ms = q->builder->first_append_ms + pkg_timeout - now_wait;
                        if (!have_deadline || key_wait_ms < wait_ms) {
                            wait_ms = key_wait_ms;
                            have_deadline = 1;
                        }
                    }
                }
            }
            int64_t checkpoint_due = producer->persistent ?
                atomic_load_explicit(&producer->persistent->next_checkpoint_ms, memory_order_acquire) : 0;
            if (checkpoint_due != 0 && (!have_deadline || checkpoint_due - now_wait < wait_ms)) {
                wait_ms = checkpoint_due - now_wait;
                have_deadline = 1;
            }
            if (have_deadline) {
                if (wait_ms > 0 && producer->config.platform.cond_timedwait_ms) {
                    (void)producer->config.platform.cond_timedwait_ms(producer->cond, producer->mutex, wait_ms);
                }
            } else {
                producer->config.platform.cond_wait(producer->cond, producer->mutex);
            }
        }
        if (producer->stop && producer->queue_count == 0 && producer->ingress_queue_count == 0 && !producer->sealed_head && !have_any_builder && !have_ingress) {
            producer->config.platform.mutex_unlock(producer->mutex);
            break;
        }
        for (;;) {
            ve_tls_ingress_task ingress_task;
            memset(&ingress_task, 0, sizeof(ingress_task));
            if (ve_tls_ingress_queue_pop_locked(producer, &ingress_task) != 0) {
                break;
            }
            int merge_rc = ve_tls_ingress_task_merge_locked(producer, &ingress_task);
            if (merge_rc != 0) {
                ve_tls_manager_drop_range(producer,
                    ingress_task.batch ? ingress_task.batch->logs_len : 0,
                    ingress_task.batch ? ingress_task.batch->start_id : 0,
                    ingress_task.batch ? ingress_task.batch->end_id : 0,
                    merge_rc == VE_TLS_INGRESS_MERGE_KEY_QUEUE_LIMIT ? "KeyQueueLimitExceeded" : "MemoryAllocFailed",
                    merge_rc == VE_TLS_INGRESS_MERGE_KEY_QUEUE_LIMIT ? "key queue limit exceeded" : "ingress merge failed");
            }
            if (ingress_task.batch) {
                ve_tls_log_builder_free(ingress_task.batch);
            }
        }
        int64_t now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        int flush_all = producer->flush_requested || producer->stop;
        producer->flush_requested = 0;
        producer->worker_flushing_count++;
        int64_t pkg_timeout = producer->config.flush_interval_ms;
        if (pkg_timeout < 0) {
            pkg_timeout = 0;
        }
        if (producer->default_builder && producer->default_builder->log_count > 0) {
            int should_seal = 0;
            if (flush_all) {
                should_seal = 1;
            } else if (pkg_timeout > 0 && now > 0 && producer->default_builder->first_append_ms > 0 &&
                       now - producer->default_builder->first_append_ms >= pkg_timeout) {
                should_seal = 1;
            }
            if (should_seal) {
                ve_tls_log_group_builder * b = producer->default_builder;
                producer->default_builder = NULL;
                b->next = NULL;
                if (producer->sealed_tail) {
                    producer->sealed_tail->next = b;
                } else {
                    producer->sealed_head = b;
                }
                producer->sealed_tail = b;
            }
        }
        for (size_t i = 0; i < producer->key_bucket_count; i++) {
            for (ve_tls_key_queue * q = producer->key_buckets[i]; q; q = q->hnext) {
                if (!q->builder || q->builder->log_count == 0) {
                    continue;
                }
                int should_seal = 0;
                if (flush_all) {
                    should_seal = 1;
                } else if (pkg_timeout > 0 && now > 0 && q->builder->first_append_ms > 0 && now - q->builder->first_append_ms >= pkg_timeout) {
                    should_seal = 1;
                }
                if (!should_seal) {
                    continue;
                }
                ve_tls_log_group_builder * b = q->builder;
                q->builder = NULL;
                if (!producer->fast_send) {
                    q->reserved_pending++;
                    b->key_slot_reserved = 1;
                }
                b->next = NULL;
                if (producer->sealed_tail) {
                    producer->sealed_tail->next = b;
                } else {
                    producer->sealed_head = b;
                }
                producer->sealed_tail = b;
            }
        }
        ve_tls_log_group_builder * sealed = producer->sealed_head;
        producer->sealed_head = NULL;
        producer->sealed_tail = NULL;
        producer->config.platform.mutex_unlock(producer->mutex);

        for (;;) {
            ve_tls_log_item item;
            int raw_slot_reserved = 0;
            producer->config.platform.mutex_lock(producer->mutex);
            int ok = ve_tls_queue_pop(producer, &item);
            if (ok == 0) {
                if (producer->persistent) producer->scratch_bytes += item.size;
                if (!producer->fast_send) {
                    const char * nk_raw = ve_tls_normalize_hash_key(producer, item.hash_key);
                    if (ve_tls_key_queue_reserve(producer, nk_raw) == 0) {
                        raw_slot_reserved = 1;
                    }
                }
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            if (ok != 0) {
                break;
            }
            ve_tls_send_task t;
            memset(&t, 0, sizeof(t));
            t.body = item.data;
            t.body_size = item.size;
            t.raw_body_size = item.size;
            t.raw_body_crc32 = item.raw_body_crc32;
            t.has_raw_body_crc32 = 1;
            t.is_raw = 1;
            t.log_count = 1;
            t.earliest = item.time_ms;
            t.latest = item.time_ms;
            t.batch_bytes = item.size;
            t.start_id = item.id;
            t.end_id = item.id;
            t.hash_key = item.hash_key;
            t.key_slot_reserved = raw_slot_reserved;
            if (producer->persistent) {
                t.scratch_owner = producer;
                t.scratch_held = item.size;
            }
            item.data = NULL;
            item.hash_key = NULL;
            ve_tls_manager_validate_and_submit(producer, &t, &item.wal_span, NULL);
        }

        while (sealed) {
            ve_tls_log_group_builder * b = sealed;
            sealed = sealed->next;
            size_t bytes_in_builder = b->logs_len;
            ve_tls_send_task t;
            ve_tls_builder_move_result move_rc = ve_tls_builder_move_to_send_task(producer, b, &t);
            if (move_rc == VE_TLS_BUILDER_MOVE_ALLOC_FAILED && producer->persistent) {
                /* Retry in place before handing the batch to the send queue.
                   The worker still owns the logs and their memory budget. */
                producer->config.platform.mutex_lock(producer->mutex);
                if (!producer->stop) {
                    (void)producer->config.platform.cond_timedwait_ms(producer->cond, producer->mutex, 50);
                }
                int retry = !producer->stop;
                producer->config.platform.mutex_unlock(producer->mutex);
                if (retry) move_rc = ve_tls_builder_move_to_send_task(producer, b, &t);
            }
            if (move_rc != VE_TLS_BUILDER_MOVE_OK) {
                ve_tls_manager_drop_range(producer, bytes_in_builder, b->start_id, b->end_id, "MemoryAllocFailed", "build body failed");
            } else {
                t.key_slot_reserved = b->key_slot_reserved;
                b->key_slot_reserved = 0;
                int transfer_rc = 0;
                if (producer->persistent) {
                    transfer_rc = ve_tls_producer_transfer_wal_body(producer, &t, bytes_in_builder);
                    if (transfer_rc == 0) bytes_in_builder = 0;
                }
                if (transfer_rc != 0) {
                    ve_tls_manager_drop_range(producer, t.batch_bytes, t.start_id, t.end_id,
                        "ProducerClosed", "producer stopped while preparing WAL batch");
                    ve_tls_manager_release_task_key_slot(producer, &t);
                    ve_tls_send_task_free(&t);
                } else {
                    ve_tls_manager_validate_and_submit(producer, &t, &b->wal_span, b);
                }
            }
            producer->config.platform.mutex_lock(producer->mutex);
            if (b->key_slot_reserved) {
                const char * nk_rb = ve_tls_normalize_hash_key(producer, b->norm_key);
                ve_tls_key_queue_unreserve(producer, nk_rb);
                b->key_slot_reserved = 0;
            }
            if (b->recovered) producer->recovery_builders--;
            bytes_in_builder += b->wal_more_cap * sizeof(*b->wal_more);
            if (producer->queue_bytes >= bytes_in_builder) {
                producer->queue_bytes -= bytes_in_builder;
            } else {
                producer->queue_bytes = 0;
            }
            if (producer->recovering) {
                producer->config.platform.cond_broadcast(producer->cond);
            } else {
                producer->config.platform.cond_signal(producer->cond);
            }
            producer->config.platform.mutex_unlock(producer->mutex);
            ve_tls_log_builder_free(b);
        }

        producer->config.platform.mutex_lock(producer->mutex);
        if (producer->worker_flushing_count > 0) {
            producer->worker_flushing_count--;
        }
        producer->config.platform.cond_broadcast(producer->send_cond);
        producer->config.platform.mutex_unlock(producer->mutex);
    }
    return NULL;
}

void * ve_tls_worker_main(void * arg) {
    return ve_tls_worker_main_builder(arg);
#if 0
    ve_tls_producer * producer = (ve_tls_producer *)arg;
    int64_t last_flush = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
    for (;;) {
        producer->config.platform.mutex_lock(producer->mutex);
        while (!producer->stop && producer->queue_count == 0 && !producer->flush_requested) {
            producer->config.platform.cond_wait(producer->cond, producer->mutex);
        }
        if (producer->stop && producer->queue_count == 0) {
            producer->config.platform.mutex_unlock(producer->mutex);
            break;
        }

        int should_flush = producer->flush_requested;
        int64_t now = producer->config.platform.time_ms ? producer->config.platform.time_ms() : 0;
        if (!should_flush && producer->stop && producer->queue_count > 0) {
            should_flush = 1;
        }
        if (!should_flush && producer->queue_count > 0 && producer->config.flush_interval_ms > 0) {
            if (now - last_flush >= producer->config.flush_interval_ms) {
                should_flush = 1;
            }
        }

        if (!should_flush) {
            producer->flush_requested = 0;
            producer->worker_flushing = 0;
            producer->config.platform.mutex_unlock(producer->mutex);
            continue;
        }
        producer->flush_requested = 0;
        producer->worker_flushing = 1;
        producer->config.platform.mutex_unlock(producer->mutex);

        ve_tls_log_item * items = NULL;
        size_t items_cap = 0;
        size_t items_len = 0;
        size_t batch_bytes = 0;
        int64_t start_id = 0;
        int64_t end_id = 0;
        int64_t earliest = 0;
        int64_t latest = 0;

        size_t byte_limit = producer->config.log_bytes_per_package > 0 ? (size_t)producer->config.log_bytes_per_package : 0;
        if (producer->config.agg_max_raw_bytes_per_request > 0) {
            size_t max_raw = (size_t)producer->config.agg_max_raw_bytes_per_request;
            if (byte_limit == 0 || byte_limit > max_raw) {
                byte_limit = max_raw;
            }
        }

        for (;;) {
            ve_tls_log_item item;
            producer->config.platform.mutex_lock(producer->mutex);
            int ok = ve_tls_queue_pop(producer, &item);
            producer->config.platform.mutex_unlock(producer->mutex);
            if (ok != 0) {
                break;
            }
            if (items_len == 0) {
                start_id = item.id;
            }
            end_id = item.id;
            batch_bytes += item.size;
            if (item.time_ms > 0) {
                if (earliest == 0 || item.time_ms < earliest) {
                    earliest = item.time_ms;
                }
                if (latest == 0 || item.time_ms > latest) {
                    latest = item.time_ms;
                }
            }
            if (items_len + 1 > items_cap) {
                size_t next = items_cap ? items_cap * 2 : 256;
                ve_tls_log_item * p = (ve_tls_log_item *)ve_tls_realloc(items, next * sizeof(ve_tls_log_item));
                if (!p) {
                    ve_tls_item_free(&item);
                    break;
                }
                items = p;
                items_cap = next;
            }
            items[items_len++] = item;
            if (producer->config.log_count_per_package > 0 && (int32_t)items_len >= producer->config.log_count_per_package) {
                break;
            }
            if (byte_limit > 0 && batch_bytes >= byte_limit) {
                break;
            }
        }

        if (items_len > 0) {
            typedef struct {
                char * key;
                ve_tls_bytes * logs;
                int64_t * times;
                int64_t * ids;
                size_t count;
                size_t cap;
                size_t bytes;
                int64_t earliest;
                int64_t latest;
                int64_t start_id;
                int64_t end_id;
            } ve_tls_group;

            ve_tls_group * groups = NULL;
            size_t groups_len = 0;
            size_t groups_cap = 0;

            for (size_t i = 0; i < items_len; i++) {
                const char * key = (items[i].hash_key && items[i].hash_key[0] != 0) ? items[i].hash_key : producer->config.hash_key;
                if (key && key[0] == 0) {
                    key = NULL;
                }
                size_t gi = (size_t)-1;
                for (size_t j = 0; j < groups_len; j++) {
                    if (!groups[j].key && !key) {
                        gi = j;
                        break;
                    }
                    if (groups[j].key && key && strcmp(groups[j].key, key) == 0) {
                        gi = j;
                        break;
                    }
                }
                if (gi == (size_t)-1) {
                    if (groups_len + 1 > groups_cap) {
                        size_t next = groups_cap ? groups_cap * 2 : 8;
                        ve_tls_group * p = (ve_tls_group *)ve_tls_realloc(groups, next * sizeof(ve_tls_group));
                        if (!p) {
                            ve_tls_metrics_emit(producer, "agg_groups_alloc_failed", 1, 0);
                            if (ve_tls_manager_requeue_item(producer, &items[i]) != 0) {
                                ve_tls_metric_inc_u64(&producer->m_logs_dropped_total, 1);
                                ve_tls_metric_inc_u64(&producer->m_bytes_dropped_total, items[i].size);
                                ve_tls_metrics_emit(producer, "log_dropped", 1, (int64_t)items[i].size);
                                ve_tls_manager_drop_item(producer, items[i].size, items[i].id, "MemoryAllocFailed", "groups realloc failed");
                            }
                            ve_tls_item_free(&items[i]);
                            continue;
                        }
                        groups = p;
                        groups_cap = next;
                    }
                    memset(&groups[groups_len], 0, sizeof(ve_tls_group));
                    if (key) {
                        groups[groups_len].key = ve_tls_strdup(key);
                        if (!groups[groups_len].key) {
                            ve_tls_metrics_emit(producer, "agg_groups_alloc_failed", 1, 0);
                            if (ve_tls_manager_requeue_item(producer, &items[i]) != 0) {
                                ve_tls_metric_inc_u64(&producer->m_logs_dropped_total, 1);
                                ve_tls_metric_inc_u64(&producer->m_bytes_dropped_total, items[i].size);
                                ve_tls_metrics_emit(producer, "log_dropped", 1, (int64_t)items[i].size);
                                ve_tls_manager_drop_item(producer, items[i].size, items[i].id, "MemoryAllocFailed", "group key strdup failed");
                            }
                            ve_tls_item_free(&items[i]);
                            continue;
                        }
                    }
                    groups[groups_len].earliest = items[i].time_ms;
                    groups[groups_len].latest = items[i].time_ms;
                    groups[groups_len].start_id = items[i].id;
                    groups[groups_len].end_id = items[i].id;
                    gi = groups_len++;
                }
                ve_tls_group * g = &groups[gi];
                if (g->count + 1 > g->cap) {
                    size_t next = g->cap ? g->cap * 2 : 256;
                    ve_tls_bytes * logs = (ve_tls_bytes *)ve_tls_malloc(next * sizeof(ve_tls_bytes));
                    int64_t * times = (int64_t *)ve_tls_malloc(next * sizeof(int64_t));
                    int64_t * ids = (int64_t *)ve_tls_malloc(next * sizeof(int64_t));
                    if (!logs || !times || !ids) {
                        ve_tls_free(logs);
                        ve_tls_free(times);
                        ve_tls_free(ids);
                        ve_tls_metrics_emit(producer, "agg_group_alloc_failed", 1, 0);
                        if (ve_tls_manager_requeue_item(producer, &items[i]) != 0) {
                            ve_tls_metric_inc_u64(&producer->m_logs_dropped_total, 1);
                            ve_tls_metric_inc_u64(&producer->m_bytes_dropped_total, items[i].size);
                            ve_tls_metrics_emit(producer, "log_dropped", 1, (int64_t)items[i].size);
                            ve_tls_manager_drop_item(producer, items[i].size, items[i].id, "MemoryAllocFailed", "group alloc failed");
                        }
                        ve_tls_item_free(&items[i]);
                        continue;
                    }
                    if (g->count > 0) {
                        memcpy(logs, g->logs, g->count * sizeof(ve_tls_bytes));
                        memcpy(times, g->times, g->count * sizeof(int64_t));
                        memcpy(ids, g->ids, g->count * sizeof(int64_t));
                    }
                    ve_tls_free(g->logs);
                    ve_tls_free(g->times);
                    ve_tls_free(g->ids);
                    g->logs = logs;
                    g->times = times;
                    g->ids = ids;
                    g->cap = next;
                }
                g->logs[g->count].data = items[i].data;
                g->logs[g->count].size = items[i].size;
                g->times[g->count] = items[i].time_ms;
                g->ids[g->count] = items[i].id;
                g->count++;
                g->bytes += items[i].size;
                if (items[i].time_ms > 0) {
                    if (g->earliest == 0 || items[i].time_ms < g->earliest) {
                        g->earliest = items[i].time_ms;
                    }
                    if (items[i].time_ms > g->latest) {
                        g->latest = items[i].time_ms;
                    }
                }
                if (items[i].id < g->start_id) {
                    g->start_id = items[i].id;
                }
                if (items[i].id > g->end_id) {
                    g->end_id = items[i].id;
                }
            }

            for (size_t gi = 0; gi < groups_len; gi++) {
                ve_tls_group * g = &groups[gi];
                if (!g->logs || g->count == 0) {
                    ve_tls_free(g->logs);
                    ve_tls_free(g->times);
                    ve_tls_free(g->ids);
                    ve_tls_free(g->key);
                    continue;
                }
                size_t max_group_logs = producer->config.agg_max_log_group_logs > 0 ? (size_t)producer->config.agg_max_log_group_logs : 10000;
                if (max_group_logs > 10000) {
                    max_group_logs = 10000;
                }
                size_t max_comp = (producer->config.agg_strategy == 1 && producer->config.agg_max_compressed_bytes_per_request > 0) ? (size_t)producer->config.agg_max_compressed_bytes_per_request : 0;

                typedef struct {
                    size_t start;
                    size_t count;
                } ve_tls_range;
                ve_tls_range * stack = (ve_tls_range *)ve_tls_calloc(1, sizeof(ve_tls_range));
                size_t stack_len = 0;
                size_t stack_cap = stack ? 1 : 0;
                if (stack) {
                    stack[stack_len++] = (ve_tls_range){0, g->count};
                }

                while (stack && stack_len > 0) {
                    ve_tls_range r = stack[--stack_len];
                    if (r.count == 0) {
                        continue;
                    }
                    ve_tls_bytes body;
                    if (ve_tls_proto_encode_log_group_list_ex2(g->logs + r.start, r.count, producer->config.source, producer->config.file_name, producer->config.log_tags, producer->config.log_tag_count, producer->config.context_flow, max_group_logs, &body) != 0 || !body.data || body.size == 0) {
                        ve_tls_bytes_free(&body);
                        continue;
                    }

                    size_t send_size = body.size;
                    ve_tls_bytes c = {0};
                    int c_rc = -2;
                    if (max_comp > 0) {
                        size_t scratch = ve_tls_compress_scratch_bound(body.size);
                        int scratch_rc = (scratch == (size_t)-1) ? -1 : ve_tls_producer_reserve_scratch_bytes(producer, scratch);
                        if (scratch_rc != 0) {
                            ve_tls_manager_drop_range(
                                producer,
                                g->bytes,
                                g->start_id,
                                g->end_id,
                                (scratch_rc == -2) ? "ProducerClosed" : (scratch_rc == -3) ? "BufferFullTimeout" : "BufferFull",
                                "buffer budget exceeded before compression");
                            ve_tls_bytes_free(&body);
                            stack_len = 0;
                            break;
                        }
                        c_rc = ve_tls_compress_apply(producer->config.compress_type, body.data, body.size, &c);
                        ve_tls_producer_release_scratch_bytes(producer, scratch);
                        if (c_rc == 0 && c.data && c.size > 0) {
                            send_size = c.size;
                        } else if (c_rc == -2) {
                            send_size = body.size;
                        } else {
                            ve_tls_error err;
                            memset(&err, 0, sizeof(err));
                            err.http_code = -1;
                            err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                            err.transport_code = 0;
                            err.retryable = 0;
                            err.error_code = ve_tls_strdup("ClientError");
                            err.error_message = ve_tls_strdup(c_rc == -1 ? "compress failed" : "unsupported compress_type");
                            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                            ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, g->start_id, g->end_id);
                            if (cbs.cb) {
                                cbs.cb(VE_TLS_DROP_ERROR, g->bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, g->start_id, g->end_id);
                            }
                            if (cbs.cb2) {
                                cbs.cb2(VE_TLS_DROP_ERROR, g->bytes, 0, &err, NULL, cbs.cb2_param, g->start_id, g->end_id);
                            }
                            ve_tls_error_free_fields(&err);
                            ve_tls_bytes_free(&c);
                            ve_tls_bytes_free(&body);
                            stack_len = 0;
                            break;
                        }
                    }

                    if (max_comp > 0 && send_size > max_comp) {
                        ve_tls_bytes_free(&c);
                        ve_tls_bytes_free(&body);
                        if (r.count <= 1) {
                            ve_tls_error err;
                            memset(&err, 0, sizeof(err));
                            err.http_code = -1;
                            err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                            err.transport_code = 0;
                            err.retryable = 0;
                            err.error_code = ve_tls_strdup("PayloadTooLarge");
                            err.error_message = ve_tls_strdup("payload too large after compression");
                            ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                            ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, g->ids[r.start], g->ids[r.start]);
                            if (cbs.cb) {
                                cbs.cb(VE_TLS_DROP_ERROR, g->logs[r.start].size, 0, NULL, err.error_message, NULL, cbs.cb_param, g->ids[r.start], g->ids[r.start]);
                            }
                            if (cbs.cb2) {
                                cbs.cb2(VE_TLS_DROP_ERROR, g->logs[r.start].size, 0, &err, NULL, cbs.cb2_param, g->ids[r.start], g->ids[r.start]);
                            }
                            ve_tls_error_free_fields(&err);
                            continue;
                        }
                        size_t left = r.count / 2;
                        size_t right = r.count - left;
                        if (stack_len + 2 > stack_cap) {
                            size_t next = stack_cap ? stack_cap * 2 : 8;
                            if (next < stack_len + 2) {
                                next = stack_len + 2;
                            }
                            if (next > (size_t)-1 / sizeof(ve_tls_range)) {
                                stack_len = 0;
                                break;
                            }
                            ve_tls_range * ns = (ve_tls_range *)ve_tls_realloc(stack, next * sizeof(ve_tls_range));
                            if (!ns) {
                                stack_len = 0;
                                break;
                            }
                            stack = ns;
                            stack_cap = next;
                        }
                        stack[stack_len++] = (ve_tls_range){r.start + left, right};
                        stack[stack_len++] = (ve_tls_range){r.start, left};
                        continue;
                    }

                    ve_tls_send_task t;
                    memset(&t, 0, sizeof(t));
                    t.body = body.data;
                    t.body_size = body.size;
                    t.raw_body_size = body.size;
                    t.log_count = (int32_t)r.count;
                    t.hash_key = g->key ? ve_tls_strdup(g->key) : NULL;
                    t.partition_id = 0;
                    int64_t s_id = g->ids[r.start];
                    int64_t e_id = g->ids[r.start];
                    int64_t earl = g->times[r.start];
                    int64_t late = g->times[r.start];
                    size_t bsum = 0;
                    for (size_t k = 0; k < r.count; k++) {
                        int64_t id = g->ids[r.start + k];
                        if (id < s_id) s_id = id;
                        if (id > e_id) e_id = id;
                        int64_t tm = g->times[r.start + k];
                        if (tm > 0) {
                            if (earl == 0 || tm < earl) earl = tm;
                            if (tm > late) late = tm;
                        }
                        bsum += g->logs[r.start + k].size;
                    }
                    t.start_id = s_id;
                    t.end_id = e_id;
                    t.earliest = earl;
                    t.latest = late;
                    t.batch_bytes = bsum;
                    if (c_rc == 0 && c.data && c.size > 0) {
                        t.precompressed = c.data;
                        t.precompressed_size = c.size;
                        c.data = NULL;
                        c.size = 0;
                    }
                    body.data = NULL;
                    body.size = 0;
                    ve_tls_metric_inc_u64(&producer->m_batches_built_total, 1);
                    producer->config.platform.mutex_lock(producer->mutex);
                    const char * nk = ve_tls_normalize_hash_key(producer, t.hash_key);
                    int reserve_ok = (ve_tls_key_queue_reserve(producer, nk) == 0);
                    producer->config.platform.mutex_unlock(producer->mutex);
                    if (!reserve_ok) {
                        ve_tls_metrics_emit(producer, "key_queue_drop", 1, 0);
                        ve_tls_error err;
                        memset(&err, 0, sizeof(err));
                        err.http_code = -1;
                        err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                        err.transport_code = 0;
                        err.retryable = 0;
                        err.error_code = ve_tls_strdup("KeyQueueLimitExceeded");
                        err.error_message = ve_tls_strdup("key queue limit exceeded");
                        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                        ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, t.start_id, t.end_id);
                        if (cbs.cb) {
                            cbs.cb(VE_TLS_DROP_ERROR, t.batch_bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, t.start_id, t.end_id);
                        }
                        if (cbs.cb2) {
                            cbs.cb2(VE_TLS_DROP_ERROR, t.batch_bytes, 0, &err, NULL, cbs.cb2_param, t.start_id, t.end_id);
                        }
                        ve_tls_error_free_fields(&err);
                        ve_tls_send_task_free(&t);
                        ve_tls_bytes_free(&c);
                        ve_tls_bytes_free(&body);
                        continue;
                    }
                    int wait_ms = 0;
                    if (producer->config.send_queue_full_policy == VE_TLS_SEND_QUEUE_FULL_BLOCK) {
                        wait_ms = producer->config.send_queue_block_timeout_ms;
                        if (wait_ms == 0) {
                            wait_ms = -1;
                        }
                    } else if (producer->config.send_queue_full_policy == VE_TLS_SEND_QUEUE_FULL_DROP_SAMPLED) {
                        int32_t n = producer->config.send_queue_sample_every_n;
                        if (n < 1) {
                            n = 1;
                        }
                        if (n == 1 || (t.end_id % n) == 0) {
                            wait_ms = producer->config.send_queue_block_timeout_ms;
                            if (wait_ms == 0) {
                                wait_ms = -1;
                            }
                        } else {
                            wait_ms = 0;
                        }
                    }
                    int push_rc = ve_tls_send_queue_push(&producer->send_queue, &t, wait_ms);
                    if (push_rc != 0) {
                        if (push_rc == -2) {
                            ve_tls_metrics_emit(producer, "send_queue_timeout_drop", 1, 0);
                        } else {
                            int stopped = 0;
                            if (producer->send_queue.platform && producer->send_queue.mutex) {
                                producer->send_queue.platform->mutex_lock(producer->send_queue.mutex);
                                stopped = producer->send_queue.stop ? 1 : 0;
                                producer->send_queue.platform->mutex_unlock(producer->send_queue.mutex);
                            }
                            if (stopped) {
                                ve_tls_metrics_emit(producer, "send_queue_stop_drop", 1, 0);
                            } else {
                                ve_tls_metrics_emit(producer, "send_queue_drop", 1, 0);
                            }
                        }
                        ve_tls_error err;
                        memset(&err, 0, sizeof(err));
                        err.http_code = -1;
                        err.transport_kind = VE_TLS_TRANSPORT_GENERIC;
                        err.transport_code = 0;
                        err.retryable = 0;
                        if (push_rc == -2) {
                            err.error_code = ve_tls_strdup("SendQueueTimeout");
                            err.error_message = ve_tls_strdup("send queue push timeout");
                        } else {
                            int stopped = 0;
                            if (producer->send_queue.platform && producer->send_queue.mutex) {
                                producer->send_queue.platform->mutex_lock(producer->send_queue.mutex);
                                stopped = producer->send_queue.stop ? 1 : 0;
                                producer->send_queue.platform->mutex_unlock(producer->send_queue.mutex);
                            }
                            if (stopped) {
                                err.error_code = ve_tls_strdup("SendQueueStopped");
                                err.error_message = ve_tls_strdup("send queue stopped");
                            } else {
                                err.error_code = ve_tls_strdup("SendQueueFull");
                                err.error_message = ve_tls_strdup("send queue full");
                            }
                        }
                        ve_tls_send_callbacks cbs = ve_tls_capture_callbacks(producer);
                        ve_tls_persistent_on_final_result(producer, VE_TLS_DROP_ERROR, t.start_id, t.end_id);
                        if (cbs.cb) {
                            cbs.cb(VE_TLS_DROP_ERROR, t.batch_bytes, 0, NULL, err.error_message, NULL, cbs.cb_param, t.start_id, t.end_id);
                        }
                        if (cbs.cb2) {
                            cbs.cb2(VE_TLS_DROP_ERROR, t.batch_bytes, 0, &err, NULL, cbs.cb2_param, t.start_id, t.end_id);
                        }
                        ve_tls_error_free_fields(&err);
                        ve_tls_send_task_free(&t);
                    } else {
                        producer->config.platform.mutex_lock(producer->mutex);
                        producer->config.platform.cond_signal(producer->send_cond);
                        producer->config.platform.mutex_unlock(producer->mutex);
                        if (producer->use_global_env) {
                            ve_tls_env_notify(producer);
                        }
                    }
                    ve_tls_bytes_free(&c);
                    ve_tls_bytes_free(&body);
                }

                ve_tls_free(stack);
                ve_tls_free(g->logs);
                ve_tls_free(g->times);
                ve_tls_free(g->ids);
                ve_tls_free(g->key);
            }
            ve_tls_free(groups);

            for (size_t i = 0; i < items_len; i++) {
                ve_tls_item_free(&items[i]);
            }
        }
        ve_tls_free(items);
        producer->config.platform.mutex_lock(producer->mutex);
        if (producer->stop) {
            if (producer->queue_count > 0) {
                producer->flush_requested = 1;
            }
        } else {
            if (producer->config.log_count_per_package > 0 && producer->queue_count >= (size_t)producer->config.log_count_per_package) {
                producer->flush_requested = 1;
            } else if (byte_limit > 0 && producer->queue_bytes >= byte_limit) {
                producer->flush_requested = 1;
            }
        }
        producer->worker_flushing = 0;
        producer->config.platform.cond_broadcast(producer->send_cond);
        producer->config.platform.mutex_unlock(producer->mutex);
        last_flush = producer->config.platform.time_ms ? producer->config.platform.time_ms() : last_flush;
    }
    return NULL;
#endif
}
