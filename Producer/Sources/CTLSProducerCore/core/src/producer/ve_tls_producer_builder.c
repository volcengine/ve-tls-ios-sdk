#include "ve_tls_producer_internal.h"
#include "ve_tls_pb_validation.h"
#include "ve_tls_alloc.h"

#include <string.h>

typedef struct {
    unsigned char * data;
    size_t len;
    size_t cap;
} ve_tls_wire_buf;

static size_t ve_tls_varint_u64_size(uint64_t v) {
    size_t n = 1;
    while (v >= 0x80) {
        n++;
        v >>= 7;
    }
    return n;
}

static size_t ve_tls_varint_u32_size(uint32_t v) {
    if (v < (1u << 7)) return 1;
    if (v < (1u << 14)) return 2;
    if (v < (1u << 21)) return 3;
    if (v < (1u << 28)) return 4;
    return 5;
}

static unsigned char * ve_tls_varint_u32_pack(uint32_t v, unsigned char * out) {
    if (v >= 0x80) {
        *out++ = (unsigned char)(v | 0x80);
        v >>= 7;
        if (v >= 0x80) {
            *out++ = (unsigned char)(v | 0x80);
            v >>= 7;
            if (v >= 0x80) {
                *out++ = (unsigned char)(v | 0x80);
                v >>= 7;
                if (v >= 0x80) {
                    *out++ = (unsigned char)(v | 0x80);
                    v >>= 7;
                }
            }
        }
    }
    *out++ = (unsigned char)v;
    return out;
}

static unsigned char * ve_tls_varint_u64_pack(uint64_t v, unsigned char * out) {
    while (v >= 0x80) {
        *out++ = (unsigned char)((v & 0x7F) | 0x80);
        v >>= 7;
    }
    *out++ = (unsigned char)v;
    return out;
}

static int ve_tls_bytes_reserve(unsigned char ** p, size_t * cap, size_t need) {
    if (*cap >= need) {
        return 0;
    }
    size_t next = *cap ? *cap : 256;
    while (next < need) {
        if (next > (size_t)-1 / 2) {
            next = need;
            break;
        }
        next *= 2;
    }
    unsigned char * np = (unsigned char *)ve_tls_payload_realloc(*p, next);
    if (!np) {
        return -1;
    }
    *p = np;
    *cap = next;
    return 0;
}

static size_t ve_tls_key_u32_size(uint32_t field_number, uint32_t wire_type) {
    uint64_t key = ((uint64_t)field_number << 3) | (uint64_t)wire_type;
    return ve_tls_varint_u64_size(key);
}

/* 防溢出加法：a + b 若回绕则返回 (size_t)-1（哨兵）。
 * 上层拿到 -1 必须直接拒绝该 log，避免基于回绕值做预算/编码。 */
static size_t ve_tls_size_add_safe(size_t a, size_t b) {
    if (a == (size_t)-1 || b == (size_t)-1) return (size_t)-1;
    if (a > (size_t)-1 - b) return (size_t)-1;
    return a + b;
}

static size_t ve_tls_bytes_field_size(uint32_t field_number, size_t n) {
    size_t k = ve_tls_key_u32_size(field_number, 2);
    size_t l = ve_tls_varint_u64_size((uint64_t)n);
    return ve_tls_size_add_safe(ve_tls_size_add_safe(k, l), n);
}

static int ve_tls_wire_reserve(ve_tls_wire_buf * b, size_t n) {
    if (!b || n > (size_t)-1 - b->len) {
        return -1;
    }
    size_t target = b->len + n;
    if (target <= b->cap) {
        return 0;
    }
    size_t next = b->cap ? b->cap : 128;
    while (next < target) {
        if (next > (size_t)-1 / 2) {
            next = target;
            break;
        }
        next *= 2;
    }
    unsigned char * p = (unsigned char *)ve_tls_realloc(b->data, next);
    if (!p) {
        return -1;
    }
    b->data = p;
    b->cap = next;
    return 0;
}

static int ve_tls_wire_put_u8(ve_tls_wire_buf * b, unsigned char v) {
    if (ve_tls_wire_reserve(b, 1) != 0) {
        return -1;
    }
    b->data[b->len++] = v;
    return 0;
}

static int ve_tls_wire_put_bytes(ve_tls_wire_buf * b, const void * p, size_t n) {
    if (n == 0) {
        return 0;
    }
    if (ve_tls_wire_reserve(b, n) != 0) {
        return -1;
    }
    memcpy(b->data + b->len, p, n);
    b->len += n;
    return 0;
}

static int ve_tls_wire_put_varint_u64(ve_tls_wire_buf * b, uint64_t v) {
    while (v >= 0x80) {
        unsigned char c = (unsigned char)((v & 0x7F) | 0x80);
        if (ve_tls_wire_put_u8(b, c) != 0) {
            return -1;
        }
        v >>= 7;
    }
    return ve_tls_wire_put_u8(b, (unsigned char)v);
}

static int ve_tls_wire_put_key(ve_tls_wire_buf * b, uint32_t field_number, uint32_t wire_type) {
    uint64_t key = ((uint64_t)field_number << 3) | (uint64_t)wire_type;
    return ve_tls_wire_put_varint_u64(b, key);
}

static int ve_tls_wire_put_len_delimited(ve_tls_wire_buf * b, const void * p, size_t n) {
    if (ve_tls_wire_put_varint_u64(b, (uint64_t)n) != 0) {
        return -1;
    }
    return ve_tls_wire_put_bytes(b, p, n);
}

static size_t ve_tls_log_content_msg_size(size_t klen, size_t vlen) {
    return ve_tls_size_add_safe(ve_tls_bytes_field_size(1, klen), ve_tls_bytes_field_size(2, vlen));
}

static size_t ve_tls_log_content_field_size(size_t klen, size_t vlen) {
    size_t msg = ve_tls_log_content_msg_size(klen, vlen);
    if (msg == (size_t)-1) return (size_t)-1;
    return ve_tls_size_add_safe(
        ve_tls_size_add_safe(ve_tls_key_u32_size(2, 2), ve_tls_varint_u64_size((uint64_t)msg)),
        msg);
}

static size_t ve_tls_log_msg_size_lens(int64_t time_ms, uint32_t time_ns, int32_t has_time_ns, const size_t * key_lens, const size_t * val_lens, size_t kv_count) {
    (void)time_ns;
    if (time_ms <= 0) {
        time_ms = 0;
        has_time_ns = 0;
    }
    uint64_t t = (uint64_t)time_ms;
    size_t n = ve_tls_size_add_safe(ve_tls_key_u32_size(1, 0), ve_tls_varint_u64_size(t));
    for (size_t i = 0; i < kv_count; i++) {
        size_t klen = key_lens ? key_lens[i] : 0;
        size_t vlen = val_lens ? val_lens[i] : 0;
        size_t f = ve_tls_log_content_field_size(klen, vlen);
        n = ve_tls_size_add_safe(n, f);
        if (n == (size_t)-1) return (size_t)-1;
    }
    if (has_time_ns) {
        n = ve_tls_size_add_safe(n, ve_tls_size_add_safe(ve_tls_key_u32_size(3, 5), 4));
    }
    return n;
}

size_t ve_tls_log_builder_estimate_kv_lens_size(int64_t time_ms, uint32_t time_ns, int32_t has_time_ns, const size_t * key_lens, const size_t * val_lens, size_t kv_count) {
    size_t msg_size = ve_tls_log_msg_size_lens(time_ms, time_ns, has_time_ns, key_lens, val_lens, kv_count);
    if (msg_size == (size_t)-1) {
        return (size_t)-1;
    }
    size_t entry_size = 1;
    if (msg_size <= UINT32_MAX) {
        entry_size += ve_tls_varint_u32_size((uint32_t)msg_size);
    } else {
        entry_size += ve_tls_varint_u64_size((uint64_t)msg_size);
    }
    entry_size = ve_tls_size_add_safe(entry_size, msg_size);
    return entry_size;
}

ve_tls_log_group_builder * ve_tls_log_builder_create(const char * norm_key) {
    ve_tls_log_group_builder * b = (ve_tls_log_group_builder *)ve_tls_calloc(1, sizeof(*b));
    if (!b) {
        return NULL;
    }
    b->logs_crc = UINT32_MAX;
    if (norm_key && norm_key[0] != 0) {
        b->norm_key = ve_tls_strdup(norm_key);
        if (!b->norm_key) {
            ve_tls_free(b);
            return NULL;
        }
    }
    return b;
}

void ve_tls_log_builder_free(ve_tls_log_group_builder * b) {
    if (!b) {
        return;
    }
    ve_tls_free(b->norm_key);
    ve_tls_payload_free(b->logs);
    ve_tls_free(b->wal_more);
    ve_tls_free(b);
}

void ve_tls_log_builder_shrink_if_needed(ve_tls_log_group_builder * b, size_t shrink_threshold, size_t shrink_to) {
    if (!b || !b->logs) {
        return;
    }
    if (b->logs_cap <= shrink_threshold) {
        return;
    }
    if (b->logs_len > shrink_to) {
        return;
    }
    if (shrink_to == 0) {
        ve_tls_payload_free(b->logs);
        b->logs = NULL;
        b->logs_cap = 0;
        return;
    }
    /* Do not shrink a reusable large builder with realloc. Darwin allocators
     * may keep the original large region resident, while the next batch then
     * grows it again and raises the process RSS high-water mark on every
     * flush. Allocate the bounded reusable block first, copy the live prefix,
     * and only then release the large allocation. Allocation failure is a
     * best-effort no-op, preserving the original builder and its data. */
    unsigned char * p = (unsigned char *)ve_tls_payload_malloc(shrink_to);
    if (!p) {
        return;
    }
    if (b->logs_len > 0) {
        memcpy(p, b->logs, b->logs_len);
    }
    ve_tls_payload_free(b->logs);
    b->logs = p;
    b->logs_cap = shrink_to;
}

int ve_tls_log_builder_append_checked(ve_tls_log_group_builder * b, const unsigned char * logs, size_t logs_len, int32_t log_count, int64_t earliest, int64_t latest, int64_t start_id, int64_t end_id, int64_t last_time_ms, uint32_t last_time_ns, int32_t last_has_time_ns, uint32_t expected_crc, int * out_source_changed) {
    if (!b || !logs || logs_len == 0 || log_count <= 0) {
        return -1;
    }
    if ((b->logs_len > b->logs_cap) || ((b->logs == NULL) != (b->logs_cap == 0)) || b->log_count < 0 ||
        logs_len > (size_t)-1 - b->logs_len || log_count > INT32_MAX - b->log_count) {
        return -1;
    }
    size_t prev_len = b->logs_len;
    size_t need = prev_len + logs_len;
    unsigned char * p = b->logs;
    size_t cap = b->logs_cap;
    if (ve_tls_bytes_reserve(&p, &cap, need) != 0) {
        return -1;
    }
    memcpy(p + prev_len, logs, logs_len);
    if (out_source_changed) {
        /* Hash the copied destination slice once to both verify source integrity
         * across the copy window and fold into b->logs_crc in O(log N). */
        uint32_t slice_crc = ve_tls_wal_crc32_update(UINT32_MAX, p + prev_len, logs_len);
        *out_source_changed = (slice_crc != expected_crc);
        if (prev_len == 0) {
            b->logs_crc = slice_crc;
        } else {
            b->logs_crc = ve_tls_wal_crc32_combine(
                b->logs_crc ^ UINT32_MAX, slice_crc ^ UINT32_MAX, logs_len) ^ UINT32_MAX;
        }
    } else {
        b->logs_crc = ve_tls_wal_crc32_update(b->logs_crc, p + prev_len, logs_len);
    }
    b->logs = p;
    b->logs_cap = cap;
    b->logs_len += logs_len;
    b->log_count += log_count;
    if (earliest > 0) {
        if (b->earliest == 0 || earliest < b->earliest) {
            b->earliest = earliest;
        }
    }
    if (latest > 0) {
        if (latest > b->latest) {
            b->latest = latest;
        }
    }
    if (b->start_id == 0 || start_id < b->start_id) {
        b->start_id = start_id;
    }
    if (end_id > b->end_id) {
        b->end_id = end_id;
    }
    b->last_time_ms = last_time_ms;
    b->last_time_ns = last_time_ns;
    b->last_has_time_ns = last_has_time_ns ? 1 : 0;
    return 0;
}

int ve_tls_log_builder_append(ve_tls_log_group_builder * b, const unsigned char * logs, size_t logs_len, int32_t log_count, int64_t earliest, int64_t latest, int64_t start_id, int64_t end_id, int64_t last_time_ms, uint32_t last_time_ns, int32_t last_has_time_ns) {
    return ve_tls_log_builder_append_checked(
        b, logs, logs_len, log_count, earliest, latest, start_id, end_id,
        last_time_ms, last_time_ns, last_has_time_ns, UINT32_MAX, NULL);
}

int ve_tls_log_builder_add_kv_lens(ve_tls_log_group_builder * b, int64_t id, int64_t time_ms, uint32_t time_ns, int32_t has_time_ns, const ve_tls_kv * kvs, const size_t * key_lens, const size_t * val_lens, size_t kv_count) {
    if (!b) {
        return -1;
    }
    if (time_ms <= 0) {
        time_ms = 0;
        has_time_ns = 0;
        time_ns = 0;
    }

    size_t msg_size = ve_tls_log_msg_size_lens(time_ms, time_ns, has_time_ns, key_lens, val_lens, kv_count);
    if (msg_size == (size_t)-1) {
        /* 输入 kv 长度合计后会触发 size_t 回绕，立即拒绝；上层 enqueue 会据此返回 INVALID。 */
        return -1;
    }
    size_t entry_size = 1;
    if (msg_size <= UINT32_MAX) {
        entry_size += ve_tls_varint_u32_size((uint32_t)msg_size);
    } else {
        entry_size += ve_tls_varint_u64_size((uint64_t)msg_size);
    }
    /* entry_size += msg_size 必须经过饱和加法防止 wrap。 */
    entry_size = ve_tls_size_add_safe(entry_size, msg_size);
    if (entry_size == (size_t)-1) {
        return -1;
    }
    size_t need = ve_tls_size_add_safe(b->logs_len, entry_size);
    if (need == (size_t)-1) {
        return -1;
    }
    if (ve_tls_bytes_reserve(&b->logs, &b->logs_cap, need) != 0) {
        return -1;
    }

    size_t old_len = b->logs_len;
    unsigned char * buf = b->logs + old_len;
    *buf++ = 0x0A;
    if (msg_size <= UINT32_MAX) {
        buf = ve_tls_varint_u32_pack((uint32_t)msg_size, buf);
    } else {
        buf = ve_tls_varint_u64_pack((uint64_t)msg_size, buf);
    }

    *buf++ = 0x08;
    if (time_ms >= 0 && (uint64_t)time_ms <= UINT32_MAX) {
        buf = ve_tls_varint_u32_pack((uint32_t)time_ms, buf);
    } else {
        buf = ve_tls_varint_u64_pack((uint64_t)time_ms, buf);
    }

    for (size_t i = 0; i < kv_count; i++) {
        const char * k = kvs[i].key ? kvs[i].key : "";
        const char * v = kvs[i].value ? kvs[i].value : "";
        size_t klen = key_lens ? key_lens[i] : 0;
        size_t vlen = val_lens ? val_lens[i] : 0;
        size_t cont_msg = ve_tls_log_content_msg_size(klen, vlen);

        *buf++ = 0x12;
        if (cont_msg <= UINT32_MAX) {
            buf = ve_tls_varint_u32_pack((uint32_t)cont_msg, buf);
        } else {
            buf = ve_tls_varint_u64_pack((uint64_t)cont_msg, buf);
        }
        *buf++ = 0x0A;
        if (klen <= UINT32_MAX) {
            buf = ve_tls_varint_u32_pack((uint32_t)klen, buf);
        } else {
            buf = ve_tls_varint_u64_pack((uint64_t)klen, buf);
        }
        if (klen > 0) {
            memcpy(buf, k, klen);
            buf += klen;
        }
        *buf++ = 0x12;
        if (vlen <= UINT32_MAX) {
            buf = ve_tls_varint_u32_pack((uint32_t)vlen, buf);
        } else {
            buf = ve_tls_varint_u64_pack((uint64_t)vlen, buf);
        }
        if (vlen > 0) {
            memcpy(buf, v, vlen);
            buf += vlen;
        }
    }

    if (has_time_ns) {
        *buf++ = 0x1D;
        buf[0] = (unsigned char)(time_ns & 0xFF);
        buf[1] = (unsigned char)((time_ns >> 8) & 0xFF);
        buf[2] = (unsigned char)((time_ns >> 16) & 0xFF);
        buf[3] = (unsigned char)((time_ns >> 24) & 0xFF);
        buf += 4;
    }

    b->logs_len = (size_t)(buf - b->logs);
    b->logs_crc = ve_tls_wal_crc32_update(b->logs_crc, b->logs + old_len, b->logs_len - old_len);
    b->log_count += 1;
    if (time_ms > 0) {
        if (b->earliest == 0 || time_ms < b->earliest) {
            b->earliest = time_ms;
        }
        if (b->latest == 0 || time_ms > b->latest) {
            b->latest = time_ms;
        }
    }
    if (b->start_id == 0) {
        b->start_id = id;
    }
    b->end_id = id;
    b->last_time_ms = time_ms;
    b->last_time_ns = time_ns;
    b->last_has_time_ns = has_time_ns ? 1 : 0;
    return 0;
}

static int ve_tls_wire_read_varint(
    const unsigned char * data,
    size_t size,
    size_t * offset,
    uint64_t * out
) {
    uint64_t value = 0;
    unsigned int shift = 0;
    if (!data || !offset || !out) {
        return -1;
    }
    for (unsigned int i = 0; i < 10 && *offset < size; i++) {
        unsigned char byte = data[(*offset)++];
        if (shift == 63 && (byte & 0xFEu) != 0) {
            return -1;
        }
        value |= (uint64_t)(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            *out = value;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

typedef struct {
    uint32_t number;
    uint32_t wire_type;
    const unsigned char * data;
    size_t size;
} ve_tls_wire_field;

static int ve_tls_wire_read_key(const unsigned char * data, size_t size, size_t * offset,
    ve_tls_wire_field * field) {
    uint64_t key;
    if (ve_tls_wire_read_varint(data, size, offset, &key) != 0 || key < 8 || key > UINT32_MAX) {
        return -1;
    }
    field->number = (uint32_t)(key >> 3);
    field->wire_type = (uint32_t)(key & 7);
    return 0;
}

static int ve_tls_wire_read_value(const unsigned char * data, size_t size, size_t * offset,
    ve_tls_wire_field * field) {
    uint64_t length;
    switch (field->wire_type) {
    case 0:
        return ve_tls_wire_read_varint(data, size, offset, &length);
    case 1:
        length = 8;
        break;
    case 2:
        if (ve_tls_wire_read_varint(data, size, offset, &length) != 0) return -1;
        break;
    case 5:
        length = 4;
        break;
    default:
        return -1;
    }
    if (length > size - *offset) return -1;
    field->data = data + *offset;
    field->size = (size_t)length;
    *offset += field->size;
    return 0;
}

static int ve_tls_wire_read_field(const unsigned char * data, size_t size, size_t * offset,
    ve_tls_wire_field * field) {
    if (ve_tls_wire_read_key(data, size, offset, field) != 0) return -1;
    return ve_tls_wire_read_value(data, size, offset, field);
}

/* LogContent and LogTag share the two string fields. */
static int ve_tls_log_kv_fields_valid(const unsigned char * data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        ve_tls_wire_field field;
        if (ve_tls_wire_read_field(data, size, &offset, &field) != 0 ||
            (field.number <= 2 && field.wire_type != 2)) {
            return 0;
        }
    }
    return 1;
}

static int ve_tls_log_fields_valid(const unsigned char * data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        ve_tls_wire_field field;
        if (ve_tls_wire_read_field(data, size, &offset, &field) != 0) return 0;
        if (field.number == 1 && field.wire_type != 0) return 0;
        if (field.number == 2 &&
            (field.wire_type != 2 || !ve_tls_log_kv_fields_valid(field.data, field.size))) return 0;
        if (field.number == 3 && field.wire_type != 5) return 0;
    }
    return 1;
}

int ve_tls_log_payload_is_group_list(const unsigned char * data, size_t size) {
    size_t offset = 0;
    int has_log = 0;
    while (offset < size) {
        ve_tls_wire_field group;
        if (ve_tls_wire_read_field(data, size, &offset, &group) != 0) return 0;
        if (group.number != 1) continue;
        if (group.wire_type != 2) return 0;
        size_t group_offset = 0;
        while (group_offset < group.size) {
            ve_tls_wire_field field;
            if (ve_tls_wire_read_field(group.data, group.size, &group_offset, &field) != 0 ||
                (field.number <= 5 && field.wire_type != 2)) {
                return 0;
            }
            if (field.number == 1) {
                if (!ve_tls_log_fields_valid(field.data, field.size)) return 0;
                has_log = 1;
            } else if (field.number == 3 && !ve_tls_log_kv_fields_valid(field.data, field.size)) {
                return 0;
            }
        }
    }
    return has_log;
}

/* Groups are deprecated but remain valid protobuf. Bound their nesting to the
 * usual protobuf recursion limit without allocating or recursing on input. */
#define VE_TLS_PB_MAX_GROUP_DEPTH 100

static int ve_tls_pb_fail(size_t * bad_offset, size_t offset) {
    if (bad_offset) *bad_offset = offset;
    return 0;
}

static int ve_tls_pb_skip_group(const unsigned char * data, size_t end, size_t * offset,
    uint32_t number, size_t * bad_offset) {
    uint32_t groups[VE_TLS_PB_MAX_GROUP_DEPTH];
    size_t depth = 1;
    groups[0] = number;
    while (*offset < end) {
        size_t tag_offset = *offset;
        ve_tls_wire_field field;
        if (ve_tls_wire_read_key(data, end, offset, &field) != 0) {
            return ve_tls_pb_fail(bad_offset, tag_offset);
        }
        if (field.wire_type == 3) {
            if (depth == VE_TLS_PB_MAX_GROUP_DEPTH) return ve_tls_pb_fail(bad_offset, tag_offset);
            groups[depth++] = field.number;
        } else if (field.wire_type == 4) {
            if (field.number != groups[depth - 1]) return ve_tls_pb_fail(bad_offset, tag_offset);
            if (--depth == 0) return 1;
        } else if (ve_tls_wire_read_value(data, end, offset, &field) != 0) {
            return ve_tls_pb_fail(bad_offset, tag_offset);
        }
    }
    return ve_tls_pb_fail(bad_offset, end);
}

typedef enum {
    VE_TLS_PB_GROUP_LIST,
    VE_TLS_PB_GROUP,
    VE_TLS_PB_LOG,
    VE_TLS_PB_KV
} ve_tls_pb_message;

/* The schema only descends list -> group -> log -> KV (or group -> KV),
 * so this recursion is bounded by four frames, independent of input. */
static int ve_tls_pb_validate_message(const unsigned char * data, size_t start, size_t end,
    ve_tls_pb_message message, int require_time, size_t * logs, size_t * bad_offset) {
    size_t offset = start;
    int has_time = 0;
    while (offset < end) {
        size_t tag_offset = offset;
        ve_tls_wire_field field;
        int expected_wire = -1;
        int nested = 0;
        ve_tls_pb_message child = VE_TLS_PB_KV;
        if (ve_tls_wire_read_key(data, end, &offset, &field) != 0) {
            return ve_tls_pb_fail(bad_offset, tag_offset);
        }
        switch (message) {
        case VE_TLS_PB_GROUP_LIST:
            if (field.number == 1) {
                expected_wire = 2;
                nested = 1;
                child = VE_TLS_PB_GROUP;
            }
            break;
        case VE_TLS_PB_GROUP:
            if (field.number <= 5) expected_wire = 2;
            if (field.number == 1) {
                nested = 1;
                child = VE_TLS_PB_LOG;
                ++*logs;
            } else if (field.number == 3) {
                nested = 1;
            }
            break;
        case VE_TLS_PB_LOG:
            if (field.number == 1) {
                expected_wire = 0;
                has_time = 1;
            }
            if (field.number == 2) {
                expected_wire = 2;
                nested = 1;
            }
            if (field.number == 3) expected_wire = 5;
            break;
        case VE_TLS_PB_KV:
            if (field.number <= 2) expected_wire = 2;
            break;
        }
        if (expected_wire >= 0 && field.wire_type != (uint32_t)expected_wire) {
            return ve_tls_pb_fail(bad_offset, tag_offset);
        }
        if (field.wire_type == 3) {
            if (!ve_tls_pb_skip_group(data, end, &offset, field.number, bad_offset)) return 0;
            continue;
        }
        if (ve_tls_wire_read_value(data, end, &offset, &field) != 0) {
            return ve_tls_pb_fail(bad_offset, tag_offset);
        }
        if (nested) {
            size_t child_start = (size_t)(field.data - data);
            if (!ve_tls_pb_validate_message(data, child_start, child_start + field.size,
                    child, require_time, logs, bad_offset)) return 0;
        }
    }
    return message != VE_TLS_PB_LOG || !require_time || has_time || ve_tls_pb_fail(bad_offset, end);
}

int ve_tls_pb_validate_batch(const unsigned char * data, size_t size, int32_t expected_logs,
    size_t * bad_offset) {
    size_t logs = 0;
    /* Raw callers (expected_logs < 0) may supply proto3-encoded logs where
     * Time=0 is omitted on the wire (e.g., server-side TimeKey extraction).
     * KV builder batches (expected_logs >= 0) always encode Time explicitly. */
    int require_time = expected_logs >= 0 ? 1 : 0;
    if (bad_offset) *bad_offset = 0;
    if (!data && size != 0) return ve_tls_pb_fail(bad_offset, 0);
    if (!ve_tls_pb_validate_message(data, 0, size, VE_TLS_PB_GROUP_LIST, require_time, &logs, bad_offset)) return 0;
    if (expected_logs < 0 ? logs == 0 : logs != (size_t)expected_logs) return ve_tls_pb_fail(bad_offset, size);
    return 1;
}

int ve_tls_pb_validate_entry(const unsigned char * data, size_t size, size_t * bad_offset) {
    size_t offset = 0;
    size_t logs = 0;
    ve_tls_wire_field field;
    if (bad_offset) *bad_offset = 0;
    if (!data || ve_tls_wire_read_key(data, size, &offset, &field) != 0 ||
        field.number != 1 || field.wire_type != 2 ||
        ve_tls_wire_read_value(data, size, &offset, &field) != 0) {
        return ve_tls_pb_fail(bad_offset, 0);
    }
    size_t child_start = (size_t)(field.data - data);
    if (!ve_tls_pb_validate_message(data, child_start, child_start + field.size,
            VE_TLS_PB_LOG, 1, &logs, bad_offset)) return 0;
    if (offset != size) return ve_tls_pb_fail(bad_offset, offset);
    return 1;
}

typedef struct {
    size_t outer_key_end;
    size_t message_start;
    size_t message_end;
    size_t value_start;
    size_t value_end;
    uint64_t value;
} ve_tls_log_time_field;

static int ve_tls_log_payload_find_time(
    const unsigned char * payload,
    size_t payload_size,
    ve_tls_log_time_field * field
) {
    size_t cursor = 0;
    uint64_t key = 0;
    uint64_t outer_size_u64 = 0;
    if (ve_tls_wire_read_varint(payload, payload_size, &cursor, &key) != 0 ||
        key != ((1u << 3) | 2u)) {
        return -2;
    }
    field->outer_key_end = cursor;
    if (ve_tls_wire_read_varint(payload, payload_size, &cursor, &outer_size_u64) != 0 ||
        outer_size_u64 > SIZE_MAX) {
        return -2;
    }
    field->message_start = cursor;
    if ((size_t)outer_size_u64 > payload_size - cursor) {
        return -2;
    }
    size_t outer_message_end = cursor + (size_t)outer_size_u64;
    field->message_end = outer_message_end;

    while (cursor < outer_message_end) {
        uint64_t field_key = 0;
        uint32_t field_number;
        uint32_t wire_type;
        if (ve_tls_wire_read_varint(payload, outer_message_end, &cursor, &field_key) != 0) {
            return -2;
        }
        field_number = (uint32_t)(field_key >> 3);
        wire_type = (uint32_t)(field_key & 7u);
        if (field_number == 1 && wire_type == 0) {
            field->value_start = cursor;
            if (ve_tls_wire_read_varint(payload, outer_message_end, &cursor, &field->value) != 0) {
                return -2;
            }
            field->value_end = cursor;
            return 0;
        }
        if (wire_type == 0) {
            uint64_t ignored = 0;
            if (ve_tls_wire_read_varint(payload, outer_message_end, &cursor, &ignored) != 0) return -2;
        } else if (wire_type == 1) {
            if (outer_message_end - cursor < 8) return -2;
            cursor += 8;
        } else if (wire_type == 2) {
            uint64_t field_size = 0;
            if (ve_tls_wire_read_varint(payload, outer_message_end, &cursor, &field_size) != 0 ||
                field_size > SIZE_MAX || (size_t)field_size > outer_message_end - cursor) return -2;
            cursor += (size_t)field_size;
        } else if (wire_type == 5) {
            if (outer_message_end - cursor < 4) return -2;
            cursor += 4;
        } else {
            return -2;
        }
    }
    return -2;
}

int64_t ve_tls_log_payload_time_ms(const unsigned char * payload, size_t payload_size) {
    ve_tls_log_time_field field;
    return ve_tls_log_payload_find_time(payload, payload_size, &field) == 0 && field.value <= INT64_MAX
        ? (int64_t)field.value : 0;
}

int ve_tls_log_payload_rewrite_time(
    const unsigned char * payload,
    size_t payload_size,
    int64_t time_ms,
    unsigned char ** out_payload,
    size_t * out_size
) {
    if (!payload || payload_size == 0 || time_ms <= 0 || !out_payload || !out_size) return -2;
    *out_payload = NULL;
    *out_size = 0;
    ve_tls_log_time_field field;
    if (ve_tls_log_payload_find_time(payload, payload_size, &field) != 0) return -2;

    size_t new_time_size = ve_tls_varint_u64_size((uint64_t)time_ms);
    size_t new_message_size = field.message_end - field.message_start - (field.value_end - field.value_start);
    new_message_size = ve_tls_size_add_safe(new_message_size, new_time_size);
    if (new_message_size == SIZE_MAX) {
        return -2;
    }
    size_t new_outer_size_size = ve_tls_varint_u64_size((uint64_t)new_message_size);
    size_t trailing_size = payload_size - field.message_end;
    size_t total_size = ve_tls_size_add_safe(field.outer_key_end, new_outer_size_size);
    total_size = ve_tls_size_add_safe(total_size, new_message_size);
    total_size = ve_tls_size_add_safe(total_size, trailing_size);
    if (total_size == SIZE_MAX) {
        return -2;
    }
    unsigned char * result = (unsigned char *)ve_tls_payload_malloc(total_size);
    if (!result) {
        return -1;
    }
    unsigned char * dst = result;
    memcpy(dst, payload, field.outer_key_end);
    dst += field.outer_key_end;
    dst = ve_tls_varint_u64_pack((uint64_t)new_message_size, dst);
    memcpy(dst, payload + field.message_start, field.value_start - field.message_start);
    dst += field.value_start - field.message_start;
    dst = ve_tls_varint_u64_pack((uint64_t)time_ms, dst);
    memcpy(dst, payload + field.value_end, field.message_end - field.value_end);
    dst += field.message_end - field.value_end;
    if (trailing_size > 0) {
        memcpy(dst, payload + field.message_end, trailing_size);
        dst += trailing_size;
    }
    *out_payload = result;
    *out_size = (size_t)(dst - result);
    return 0;
}

static int ve_tls_pb_skip_wire_value(
    const unsigned char * data,
    size_t end,
    uint32_t wire_type,
    size_t * cursor
) {
    if (wire_type == 0) {
        uint64_t ignored = 0;
        return ve_tls_wire_read_varint(data, end, cursor, &ignored);
    }
    if (wire_type == 1) {
        if (end - *cursor < 8) return -2;
        *cursor += 8;
        return 0;
    }
    if (wire_type == 2) {
        uint64_t len = 0;
        if (ve_tls_wire_read_varint(data, end, cursor, &len) != 0 ||
            len > SIZE_MAX || (size_t)len > end - *cursor) {
            return -2;
        }
        *cursor += (size_t)len;
        return 0;
    }
    if (wire_type == 5) {
        if (end - *cursor < 4) return -2;
        *cursor += 4;
        return 0;
    }
    return -2;
}

static uint32_t ve_tls_pb_read_u32_le(const unsigned char * p) {
    return (uint32_t)p[0] |
        ((uint32_t)p[1] << 8) |
        ((uint32_t)p[2] << 16) |
        ((uint32_t)p[3] << 24);
}

static unsigned char * ve_tls_pb_write_u32_le(unsigned char * dst, uint32_t v) {
    dst[0] = (unsigned char)(v & 0xFFu);
    dst[1] = (unsigned char)((v >> 8) & 0xFFu);
    dst[2] = (unsigned char)((v >> 16) & 0xFFu);
    dst[3] = (unsigned char)((v >> 24) & 0xFFu);
    return dst + 4;
}

static int ve_tls_pb_measure_log(
    const unsigned char * data,
    size_t len,
    int64_t send_time_ms,
    uint32_t send_time_ns,
    int32_t has_time_ns,
    size_t * out_new_len,
    int * out_changed,
    int64_t * io_max_delay_ms,
    int * io_same_layout
) {
    size_t cursor = 0;
    size_t new_len = 0;
    size_t new_time_len = ve_tls_varint_u64_size((uint64_t)send_time_ms);
    int time_count = 0;
    int time_ns_count = 0;
    int changed = 0;

    while (cursor < len) {
        size_t field_start = cursor;
        uint64_t key = 0;
        if (ve_tls_wire_read_varint(data, len, &cursor, &key) != 0) return -2;
        uint32_t field_number = (uint32_t)(key >> 3);
        uint32_t wire_type = (uint32_t)(key & 7u);
        size_t key_len = cursor - field_start;

        if (field_number == 1 && wire_type == 0) {
            size_t val_start = cursor;
            uint64_t old_time = 0;
            if (ve_tls_wire_read_varint(data, len, &cursor, &old_time) != 0) return -2;
            size_t old_val_len = cursor - val_start;
            time_count++;
            if (old_time != (uint64_t)send_time_ms) changed = 1;
            if (io_max_delay_ms && old_time <= (uint64_t)INT64_MAX &&
                (int64_t)old_time < send_time_ms) {
                int64_t delay = send_time_ms - (int64_t)old_time;
                if (delay > *io_max_delay_ms) *io_max_delay_ms = delay;
            }
            if (old_val_len != new_time_len && io_same_layout) *io_same_layout = 0;
            new_len = ve_tls_size_add_safe(new_len, ve_tls_size_add_safe(key_len, new_time_len));
        } else if (field_number == 3 && wire_type == 5) {
            if (len - cursor < 4) return -2;
            uint32_t old_ns = ve_tls_pb_read_u32_le(data + cursor);
            cursor += 4;
            time_ns_count++;
            if (has_time_ns && time_ns_count == 1) {
                if (old_ns != send_time_ns) changed = 1;
                new_len = ve_tls_size_add_safe(new_len, cursor - field_start);
            } else {
                changed = 1;
                if (io_same_layout) *io_same_layout = 0;
            }
        } else {
            if (ve_tls_pb_skip_wire_value(data, len, wire_type, &cursor) != 0) return -2;
            new_len = ve_tls_size_add_safe(new_len, cursor - field_start);
        }
        if (new_len == SIZE_MAX) return -2;
    }

    if (time_count == 0) return -2;
    if (has_time_ns && time_ns_count == 0) {
        new_len = ve_tls_size_add_safe(new_len, 5);
        if (new_len == SIZE_MAX) return -2;
        changed = 1;
        if (io_same_layout) *io_same_layout = 0;
    }
    if (io_same_layout && (time_count != 1 || time_ns_count != (has_time_ns ? 1 : 0))) {
        *io_same_layout = 0;
    }
    *out_new_len = new_len;
    if (out_changed) *out_changed = changed;
    return 0;
}

static int ve_tls_pb_measure_group(
    const unsigned char * data,
    size_t len,
    int64_t send_time_ms,
    uint32_t send_time_ns,
    int32_t has_time_ns,
    size_t * out_new_len,
    int32_t * io_rewritten_logs,
    int64_t * io_max_delay_ms,
    int * io_same_layout
) {
    size_t cursor = 0;
    size_t new_len = 0;

    while (cursor < len) {
        size_t field_start = cursor;
        uint64_t key = 0;
        if (ve_tls_wire_read_varint(data, len, &cursor, &key) != 0) return -2;
        uint32_t field_number = (uint32_t)(key >> 3);
        uint32_t wire_type = (uint32_t)(key & 7u);
        size_t key_len = cursor - field_start;

        if (field_number == 1 && wire_type == 2) {
            uint64_t old_log_len_u64 = 0;
            if (ve_tls_wire_read_varint(data, len, &cursor, &old_log_len_u64) != 0 ||
                old_log_len_u64 > SIZE_MAX || (size_t)old_log_len_u64 > len - cursor) {
                return -2;
            }
            size_t old_log_len = (size_t)old_log_len_u64;
            size_t new_log_len = 0;
            int log_changed = 0;
            int rc = ve_tls_pb_measure_log(
                data + cursor,
                old_log_len,
                send_time_ms,
                send_time_ns,
                has_time_ns,
                &new_log_len,
                &log_changed,
                io_max_delay_ms,
                io_same_layout);
            if (rc != 0) return rc;
            cursor += old_log_len;
            if (log_changed && io_rewritten_logs && *io_rewritten_logs < INT32_MAX) {
                (*io_rewritten_logs)++;
            }
            if (new_log_len != old_log_len && io_same_layout) *io_same_layout = 0;
            size_t entry_len = ve_tls_size_add_safe(
                key_len,
                ve_tls_size_add_safe(ve_tls_varint_u64_size((uint64_t)new_log_len), new_log_len));
            new_len = ve_tls_size_add_safe(new_len, entry_len);
        } else {
            if (ve_tls_pb_skip_wire_value(data, len, wire_type, &cursor) != 0) return -2;
            new_len = ve_tls_size_add_safe(new_len, cursor - field_start);
        }
        if (new_len == SIZE_MAX) return -2;
    }

    *out_new_len = new_len;
    return 0;
}

static unsigned char * ve_tls_pb_write_rewritten_log(
    const unsigned char * data,
    size_t len,
    int64_t send_time_ms,
    uint32_t send_time_ns,
    int32_t has_time_ns,
    unsigned char * dst,
    unsigned char * dst_end
) {
    size_t cursor = 0;
    int wrote_time_ns = 0;
    size_t time_varint_len = ve_tls_varint_u64_size((uint64_t)send_time_ms);

    while (cursor < len) {
        size_t field_start = cursor;
        uint64_t key = 0;
        if (ve_tls_wire_read_varint(data, len, &cursor, &key) != 0) return NULL;
        uint32_t field_number = (uint32_t)(key >> 3);
        uint32_t wire_type = (uint32_t)(key & 7u);
        size_t key_len = cursor - field_start;

        if (field_number == 1 && wire_type == 0) {
            uint64_t ignored = 0;
            if (ve_tls_wire_read_varint(data, len, &cursor, &ignored) != 0) return NULL;
            if ((size_t)(dst_end - dst) < key_len ||
                (size_t)(dst_end - dst) - key_len < time_varint_len) {
                return NULL;
            }
            memcpy(dst, data + field_start, key_len);
            dst += key_len;
            dst = ve_tls_varint_u64_pack((uint64_t)send_time_ms, dst);
        } else if (field_number == 3 && wire_type == 5) {
            if (len - cursor < 4) return NULL;
            cursor += 4;
            if (has_time_ns && !wrote_time_ns) {
                if ((size_t)(dst_end - dst) < key_len ||
                    (size_t)(dst_end - dst) - key_len < 4) {
                    return NULL;
                }
                memcpy(dst, data + field_start, key_len);
                dst += key_len;
                dst = ve_tls_pb_write_u32_le(dst, send_time_ns);
                wrote_time_ns = 1;
            }
        } else {
            if (ve_tls_pb_skip_wire_value(data, len, wire_type, &cursor) != 0) return NULL;
            size_t field_len = cursor - field_start;
            if ((size_t)(dst_end - dst) < field_len) return NULL;
            memcpy(dst, data + field_start, field_len);
            dst += field_len;
        }
    }

    if (has_time_ns && !wrote_time_ns) {
        if ((size_t)(dst_end - dst) < 5) return NULL;
        *dst++ = (unsigned char)((3u << 3) | 5u);
        dst = ve_tls_pb_write_u32_le(dst, send_time_ns);
    }
    return dst;
}

static int ve_tls_pb_patch_same_layout(
    unsigned char * data,
    size_t size,
    int64_t send_time_ms,
    uint32_t send_time_ns,
    int32_t has_time_ns
) {
    size_t cursor = 0;
    size_t target_varint_len = ve_tls_varint_u64_size((uint64_t)send_time_ms);
    while (cursor < size) {
        uint64_t key = 0;
        if (ve_tls_wire_read_varint(data, size, &cursor, &key) != 0) return -2;
        uint32_t field_number = (uint32_t)(key >> 3);
        uint32_t wire_type = (uint32_t)(key & 7u);
        if (field_number == 1 && wire_type == 2) {
            uint64_t group_len = 0;
            if (ve_tls_wire_read_varint(data, size, &cursor, &group_len) != 0 ||
                group_len > SIZE_MAX || (size_t)group_len > size - cursor) {
                return -2;
            }
            size_t group_end = cursor + (size_t)group_len;
            while (cursor < group_end) {
                uint64_t gkey = 0;
                if (ve_tls_wire_read_varint(data, group_end, &cursor, &gkey) != 0) return -2;
                uint32_t gnum = (uint32_t)(gkey >> 3);
                uint32_t gwire = (uint32_t)(gkey & 7u);
                if (gnum == 1 && gwire == 2) {
                    uint64_t log_len = 0;
                    if (ve_tls_wire_read_varint(data, group_end, &cursor, &log_len) != 0 ||
                        log_len > SIZE_MAX || (size_t)log_len > group_end - cursor) {
                        return -2;
                    }
                    size_t log_end = cursor + (size_t)log_len;
                    while (cursor < log_end) {
                        uint64_t lkey = 0;
                        if (ve_tls_wire_read_varint(data, log_end, &cursor, &lkey) != 0) return -2;
                        uint32_t lnum = (uint32_t)(lkey >> 3);
                        uint32_t lwire = (uint32_t)(lkey & 7u);
                        if (lnum == 1 && lwire == 0) {
                            size_t val_start = cursor;
                            uint64_t ignored = 0;
                            if (ve_tls_wire_read_varint(data, log_end, &cursor, &ignored) != 0) return -2;
                            if (cursor - val_start != target_varint_len) return -2;
                            (void)ve_tls_varint_u64_pack((uint64_t)send_time_ms, data + val_start);
                        } else if (lnum == 3 && lwire == 5) {
                            if (log_end - cursor < 4) return -2;
                            if (has_time_ns) {
                                (void)ve_tls_pb_write_u32_le(data + cursor, send_time_ns);
                            }
                            cursor += 4;
                        } else {
                            if (ve_tls_pb_skip_wire_value(data, log_end, lwire, &cursor) != 0) return -2;
                        }
                    }
                } else {
                    if (ve_tls_pb_skip_wire_value(data, group_end, gwire, &cursor) != 0) return -2;
                }
            }
        } else {
            if (ve_tls_pb_skip_wire_value(data, size, wire_type, &cursor) != 0) return -2;
        }
    }
    return 0;
}

int ve_tls_pb_rewrite_batch_time(
    const unsigned char * body,
    size_t body_size,
    int64_t send_time_ms,
    uint32_t send_time_ns,
    int32_t has_time_ns,
    unsigned char ** out_body,
    size_t * out_size,
    int32_t * out_rewritten_logs,
    int64_t * out_max_delay_ms
) {
    if (!body || body_size == 0 || send_time_ms <= 0 || !out_body || !out_size) {
        return -2;
    }
    *out_body = NULL;
    *out_size = 0;
    if (out_rewritten_logs) *out_rewritten_logs = 0;
    if (out_max_delay_ms) *out_max_delay_ms = 0;

    if (has_time_ns && send_time_ns >= 1000000U) {
        has_time_ns = 0;
        send_time_ns = 0;
    }

    size_t cursor = 0;
    size_t total_size = 0;
    int32_t rewritten_logs = 0;
    int64_t max_delay_ms = 0;
    int same_layout = 1;

    while (cursor < body_size) {
        size_t field_start = cursor;
        uint64_t key = 0;
        if (ve_tls_wire_read_varint(body, body_size, &cursor, &key) != 0) return -2;
        uint32_t field_number = (uint32_t)(key >> 3);
        uint32_t wire_type = (uint32_t)(key & 7u);
        size_t key_len = cursor - field_start;

        if (field_number == 1 && wire_type == 2) {
            uint64_t old_group_len_u64 = 0;
            if (ve_tls_wire_read_varint(body, body_size, &cursor, &old_group_len_u64) != 0 ||
                old_group_len_u64 > SIZE_MAX || (size_t)old_group_len_u64 > body_size - cursor) {
                return -2;
            }
            size_t old_group_len = (size_t)old_group_len_u64;
            size_t new_group_len = 0;
            int rc = ve_tls_pb_measure_group(
                body + cursor,
                old_group_len,
                send_time_ms,
                send_time_ns,
                has_time_ns,
                &new_group_len,
                &rewritten_logs,
                &max_delay_ms,
                &same_layout);
            if (rc != 0) return rc;
            cursor += old_group_len;
            if (new_group_len != old_group_len) same_layout = 0;
            size_t entry_len = ve_tls_size_add_safe(
                key_len,
                ve_tls_size_add_safe(ve_tls_varint_u64_size((uint64_t)new_group_len), new_group_len));
            total_size = ve_tls_size_add_safe(total_size, entry_len);
        } else {
            if (ve_tls_pb_skip_wire_value(body, body_size, wire_type, &cursor) != 0) return -2;
            total_size = ve_tls_size_add_safe(total_size, cursor - field_start);
        }
        if (total_size == SIZE_MAX) return -2;
    }

    unsigned char * result = (unsigned char *)ve_tls_payload_malloc(total_size);
    if (!result) {
        return -1;
    }

    if (same_layout && total_size == body_size) {
        memcpy(result, body, body_size);
        if (ve_tls_pb_patch_same_layout(result, total_size, send_time_ms, send_time_ns, has_time_ns) != 0) {
            ve_tls_payload_free(result);
            return -2;
        }
    } else {
        unsigned char * dst = result;
        unsigned char * dst_end = result + total_size;
        cursor = 0;
        while (cursor < body_size) {
            size_t field_start = cursor;
            uint64_t key = 0;
            if (ve_tls_wire_read_varint(body, body_size, &cursor, &key) != 0) {
                ve_tls_payload_free(result);
                return -2;
            }
            uint32_t field_number = (uint32_t)(key >> 3);
            uint32_t wire_type = (uint32_t)(key & 7u);
            size_t key_len = cursor - field_start;

            if (field_number == 1 && wire_type == 2) {
                uint64_t old_group_len_u64 = 0;
                if (ve_tls_wire_read_varint(body, body_size, &cursor, &old_group_len_u64) != 0 ||
                    old_group_len_u64 > SIZE_MAX || (size_t)old_group_len_u64 > body_size - cursor) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                size_t old_group_len = (size_t)old_group_len_u64;
                size_t new_group_len = 0;
                if (ve_tls_pb_measure_group(
                        body + cursor, old_group_len, send_time_ms, send_time_ns, has_time_ns,
                        &new_group_len, NULL, NULL, NULL) != 0) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                size_t glen_vsize = ve_tls_varint_u64_size((uint64_t)new_group_len);
                if ((size_t)(dst_end - dst) < key_len ||
                    (size_t)(dst_end - dst) - key_len < glen_vsize ||
                    (size_t)(dst_end - dst) - key_len - glen_vsize < new_group_len) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                memcpy(dst, body + field_start, key_len);
                dst += key_len;
                dst = ve_tls_varint_u64_pack((uint64_t)new_group_len, dst);
                unsigned char * group_dst_end = dst + new_group_len;

                const unsigned char * group_data = body + cursor;
                size_t gcursor = 0;
                while (gcursor < old_group_len) {
                    size_t gfield_start = gcursor;
                    uint64_t gkey = 0;
                    if (ve_tls_wire_read_varint(group_data, old_group_len, &gcursor, &gkey) != 0) {
                        ve_tls_payload_free(result);
                        return -2;
                    }
                    uint32_t gnum = (uint32_t)(gkey >> 3);
                    uint32_t gwire = (uint32_t)(gkey & 7u);
                    size_t gkey_len = gcursor - gfield_start;

                    if (gnum == 1 && gwire == 2) {
                        uint64_t old_log_len_u64 = 0;
                        if (ve_tls_wire_read_varint(group_data, old_group_len, &gcursor, &old_log_len_u64) != 0 ||
                            old_log_len_u64 > SIZE_MAX || (size_t)old_log_len_u64 > old_group_len - gcursor) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        size_t old_log_len = (size_t)old_log_len_u64;
                        size_t new_log_len = 0;
                        if (ve_tls_pb_measure_log(
                                group_data + gcursor, old_log_len, send_time_ms, send_time_ns, has_time_ns,
                                &new_log_len, NULL, NULL, NULL) != 0) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        size_t llen_vsize = ve_tls_varint_u64_size((uint64_t)new_log_len);
                        if ((size_t)(group_dst_end - dst) < gkey_len ||
                            (size_t)(group_dst_end - dst) - gkey_len < llen_vsize ||
                            (size_t)(group_dst_end - dst) - gkey_len - llen_vsize < new_log_len) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        memcpy(dst, group_data + gfield_start, gkey_len);
                        dst += gkey_len;
                        dst = ve_tls_varint_u64_pack((uint64_t)new_log_len, dst);
                        unsigned char * log_dst_end = dst + new_log_len;
                        dst = ve_tls_pb_write_rewritten_log(
                            group_data + gcursor, old_log_len, send_time_ms, send_time_ns, has_time_ns,
                            dst, log_dst_end);
                        if (!dst || dst != log_dst_end) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        gcursor += old_log_len;
                    } else {
                        if (ve_tls_pb_skip_wire_value(group_data, old_group_len, gwire, &gcursor) != 0) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        size_t flen = gcursor - gfield_start;
                        if ((size_t)(group_dst_end - dst) < flen) {
                            ve_tls_payload_free(result);
                            return -2;
                        }
                        memcpy(dst, group_data + gfield_start, flen);
                        dst += flen;
                    }
                }
                if (dst != group_dst_end) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                cursor += old_group_len;
            } else {
                if (ve_tls_pb_skip_wire_value(body, body_size, wire_type, &cursor) != 0) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                size_t flen = cursor - field_start;
                if ((size_t)(dst_end - dst) < flen) {
                    ve_tls_payload_free(result);
                    return -2;
                }
                memcpy(dst, body + field_start, flen);
                dst += flen;
            }
        }
        if (dst != dst_end) {
            ve_tls_payload_free(result);
            return -2;
        }
    }

    *out_body = result;
    *out_size = total_size;
    if (out_rewritten_logs) *out_rewritten_logs = rewritten_logs;
    if (out_max_delay_ms) *out_max_delay_ms = max_delay_ms;
    return 0;
}

int ve_tls_producer_build_group_suffix(ve_tls_producer * producer) {
    if (!producer) {
        return -1;
    }
    ve_tls_free(producer->cfg_group_suffix);
    producer->cfg_group_suffix = NULL;
    producer->cfg_group_suffix_len = 0;
    ve_tls_wire_buf b = {0};
    const char * source = producer->config.source;
    const char * file_name = producer->config.file_name;
    const char * context_flow = producer->config.context_flow;
    if (source && source[0] != 0) {
        if (ve_tls_wire_put_key(&b, 2, 2) != 0) goto fail;
        if (ve_tls_wire_put_len_delimited(&b, source, strlen(source)) != 0) goto fail;
    }
    if (file_name && file_name[0] != 0) {
        if (ve_tls_wire_put_key(&b, 4, 2) != 0) goto fail;
        if (ve_tls_wire_put_len_delimited(&b, file_name, strlen(file_name)) != 0) goto fail;
    }
    if (producer->config.log_tags && producer->config.log_tag_count > 0) {
        for (size_t i = 0; i < producer->config.log_tag_count; i++) {
            const char * k = producer->config.log_tags[i].key ? producer->config.log_tags[i].key : "";
            const char * v = producer->config.log_tags[i].value ? producer->config.log_tags[i].value : "";
            size_t klen = strlen(k);
            size_t vlen = strlen(v);
            size_t msg = ve_tls_log_content_msg_size(klen, vlen);
            if (ve_tls_wire_put_key(&b, 3, 2) != 0) goto fail;
            if (ve_tls_wire_put_varint_u64(&b, (uint64_t)msg) != 0) goto fail;
            if (ve_tls_wire_put_key(&b, 1, 2) != 0) goto fail;
            if (ve_tls_wire_put_len_delimited(&b, k, klen) != 0) goto fail;
            if (ve_tls_wire_put_key(&b, 2, 2) != 0) goto fail;
            if (ve_tls_wire_put_len_delimited(&b, v, vlen) != 0) goto fail;
        }
    }
    if (context_flow && context_flow[0] != 0) {
        if (ve_tls_wire_put_key(&b, 5, 2) != 0) goto fail;
        if (ve_tls_wire_put_len_delimited(&b, context_flow, strlen(context_flow)) != 0) goto fail;
    }
    producer->cfg_group_suffix = b.data;
    producer->cfg_group_suffix_len = b.len;
    return 0;
fail:
    ve_tls_free(b.data);
    return -1;
}

static int ve_tls_builder_group_sizes(
    const ve_tls_producer * producer,
    const ve_tls_log_group_builder * b,
    size_t * group_len,
    size_t * prefix_len,
    size_t * total_len
) {
    size_t group;
    size_t prefix;
    if (!producer || !b || !group_len || !prefix_len || !total_len) {
        return -1;
    }
    if (b->logs_len > 0 && !b->logs) {
        return -1;
    }
    group = ve_tls_size_add_safe(b->logs_len, producer->cfg_group_suffix_len);
    if (group == (size_t)-1) {
        return -1;
    }
    prefix = ve_tls_size_add_safe(
        ve_tls_key_u32_size(1, 2),
        ve_tls_varint_u64_size((uint64_t)group));
    if (prefix == (size_t)-1) {
        return -1;
    }
    *total_len = ve_tls_size_add_safe(prefix, group);
    if (*total_len == (size_t)-1) {
        return -1;
    }
    *group_len = group;
    *prefix_len = prefix;
    return 0;
}

static int ve_tls_builder_fill_task_metadata(
    const ve_tls_log_group_builder * b,
    size_t group_len,
    ve_tls_send_task * out
) {
    out->log_count = b->log_count;
    out->earliest = b->earliest;
    out->latest = b->latest;
    out->batch_bytes = group_len;
    out->start_id = b->start_id;
    out->end_id = b->end_id;
    if (b->norm_key && b->norm_key[0] != 0) {
        out->hash_key = ve_tls_strdup(b->norm_key);
        if (!out->hash_key) {
            return -1;
        }
    }
    return 0;
}

static void ve_tls_builder_seal_body(
    const ve_tls_producer * producer, const ve_tls_log_group_builder * b,
    ve_tls_send_task * out, unsigned char * body, size_t prefix_len, size_t group_len, size_t total_len
) {
    unsigned char * cursor = ve_tls_varint_u64_pack(0x0Au, body);
    ve_tls_varint_u64_pack((uint64_t)group_len, cursor);
    if (producer->cfg_group_suffix_len > 0) {
        memcpy(body + prefix_len + b->logs_len, producer->cfg_group_suffix, producer->cfg_group_suffix_len);
    }
    /* Check the builder bytes at their final offset once, then combine with
     * prefix and suffix in O(log N) to derive the exact full-body CRC32. */
    uint32_t logs_crc = ve_tls_wal_crc32_update(UINT32_MAX, body + prefix_len, b->logs_len);
    out->integrity_failed = b->integrity_failed || logs_crc != b->logs_crc;
    uint32_t prefix_crc = ve_tls_wal_crc32(body, prefix_len);
    uint32_t raw_crc = ve_tls_wal_crc32_combine(prefix_crc, logs_crc ^ UINT32_MAX, b->logs_len);
    if (producer->cfg_group_suffix_len > 0) {
        raw_crc = ve_tls_wal_crc32_update(
            raw_crc ^ UINT32_MAX,
            body + prefix_len + b->logs_len,
            producer->cfg_group_suffix_len) ^ UINT32_MAX;
    }
    out->body = body;
    out->body_size = out->raw_body_size = total_len;
    out->raw_body_crc32 = raw_crc;
    out->has_raw_body_crc32 = 1;
}

int ve_tls_builder_to_send_task(ve_tls_producer * producer, ve_tls_log_group_builder * b, ve_tls_send_task * out) {
    size_t group_len;
    size_t prefix_len;
    size_t total_len;
    if (!producer || !b || !out) return -1;
    memset(out, 0, sizeof(*out));
    if (ve_tls_builder_group_sizes(producer, b, &group_len, &prefix_len, &total_len) != 0) return -1;
    if (ve_tls_builder_fill_task_metadata(b, group_len, out) != 0) return -1;
    unsigned char * body = ve_tls_payload_malloc(total_len);
    if (!body) {
        ve_tls_send_task_free(out);
        return -1;
    }
    if (b->logs_len > 0) memcpy(body + prefix_len, b->logs, b->logs_len);
    ve_tls_builder_seal_body(producer, b, out, body, prefix_len, group_len, total_len);
    return 0;
}

ve_tls_builder_move_result ve_tls_builder_move_to_send_task(
    ve_tls_producer * producer,
    ve_tls_log_group_builder * b,
    ve_tls_send_task * out
) {
    size_t group_len;
    size_t prefix_len;
    size_t total_len;
    unsigned char * body;
    if (!producer || !b || !out) {
        return VE_TLS_BUILDER_MOVE_INVALID;
    }
    memset(out, 0, sizeof(*out));
    if (ve_tls_builder_group_sizes(producer, b, &group_len, &prefix_len, &total_len) != 0) {
        return VE_TLS_BUILDER_MOVE_INVALID;
    }
    /* Leave the sealed batch intact until metadata and the complete
       envelope fit, so a failed allocation can be retried. */
    if (ve_tls_builder_fill_task_metadata(b, group_len, out) != 0) {
        ve_tls_send_task_free(out);
        return VE_TLS_BUILDER_MOVE_ALLOC_FAILED;
    }
    body = b->logs;
    if (b->logs_cap < total_len) {
        /* Grow only to the exact envelope size. The generic wire builder
         * doubles capacity and creates a second roughly 2 MiB allocation for
         * a 1 MiB batch, which raises Darwin allocator RSS high-water. */
        body = (unsigned char *)ve_tls_payload_realloc(body, total_len);
        if (!body) {
            ve_tls_send_task_free(out);
            return VE_TLS_BUILDER_MOVE_ALLOC_FAILED;
        }
        b->logs = body;
        b->logs_cap = total_len;
    }
    if (b->logs_len > 0) {
        memmove(body + prefix_len, body, b->logs_len);
    }
    ve_tls_builder_seal_body(producer, b, out, body, prefix_len, group_len, total_len);
    b->logs = NULL;
    b->logs_len = 0;
    b->logs_cap = 0;
    b->logs_crc = UINT32_MAX;
    b->integrity_failed = 0;
    return VE_TLS_BUILDER_MOVE_OK;
}
