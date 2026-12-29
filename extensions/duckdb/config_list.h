#ifndef IB_DUCK_CONFIG_LIST_H
#define IB_DUCK_CONFIG_LIST_H

#include "packed.h"

// SET transports a list literal, with quoted strings and bare NULLs.
// Build the same packed value used for vector cells, so the callback
// receives an ordinary typed list, including empty and null elements.
static bool varchar_list(const logical *type) {
    return type->kind == IB_LIST && !type->stride && type->count == 1 &&
           type->fields[0].child->kind == IB_VARCHAR && !type->fields[0].child->alias;
}

static bool list_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

static void patch_length(ib_writer *w, size_t at, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) w->data[at + i] = (uint8_t)(value >> (i * 8));
}

static bool pack_list(ib_writer *w, duckdb_v2_str text) {
    if (text.len > (8u << 20) || !text.ptr) return false;
    const char *p = text.ptr, *end = p + text.len;
    while (p < end && list_space(*p)) ++p;
    while (end > p && list_space(end[-1])) --end;
    if (end - p < 2 || *p++ != '[' || *--end != ']' || !ib_write_u32(w, 0)) return false;
    while (p < end && list_space(*p)) ++p;
    if (p == end) return true;
    uint32_t count = 0;
    for (;;) {
        while (p < end && list_space(*p)) ++p;
        size_t start = w->size;
        if (!ib_write_u8(w, 1) || !ib_write_u32(w, 0)) return false;
        size_t keep = w->size;
        char quote = 0;
        bool quoted = false;
        while (p < end) {
            char c = *p;
            if (!quote && c == ',') break;
            ++p;
            if (quote) {
                if (c == quote) { quote = 0; continue; }
                if (c == '\\') {
                    if (p == end) return false;
                    c = *p++;
                }
            } else if (c == '\'' || c == '"') {
                quote = c;
                quoted = true;
                continue;
            } else if (c == '[' || c == ']') return false;
            if (!ib_write_u8(w, (uint8_t)c)) return false;
            if (quote || !list_space(c)) keep = w->size;
        }
        if (quote) return false;
        w->size = keep;
        duckdb_v2_str item = {(const char *)w->data + start + 5, keep - start - 5};
        if (!quoted && ib_duck_same_identifier(item, TEXT("NULL"))) {
            w->data[start] = 0;
            w->size = start + 1;
        } else patch_length(w, start + 1, (uint32_t)item.len);
        ++count;
        if (p == end) break;
        ++p;
    }
    patch_length(w, 0, count);
    return true;
}

static DUCKDB_V2_ERROR cast_list(logical *type, duckdb_v2_str text, value_handle *out, error_handle *err) {
    ib_writer w = {0};
    if (!pack_list(&w, text)) {
        free(w.data);
        return bad_cast(err);
    }
    ib_string cell = {(const char *)w.data, w.size};
    uint8_t valid = 1;
    *out = ib_duck_value(type, &(ib_vector){IB_LIST, &cell, &valid});
    free(w.data);
    return *out ? OK : oom(err);
}

static bool list_item(ib_writer *w, const char *data, uint32_t size) {
    if (!ib_duck_utf8(data, size)) return false;
    bool quote = !size || list_space(data[0]) || list_space(data[size - 1]) ||
                 ib_duck_same_identifier((duckdb_v2_str){data, size}, TEXT("NULL"));
    for (uint32_t i = 0; !quote && i < size; ++i)
        quote = strchr("[]{}()=,:\"'\\", data[i]) != NULL;
    if (!quote) return ib_write(w, data, size);
    if (!ib_write_u8(w, '\'')) return false;
    for (uint32_t i = 0; i < size; ++i) {
        if ((data[i] == '\'' || data[i] == '\\') && !ib_write_u8(w, '\\')) return false;
        if (!ib_write_u8(w, (uint8_t)data[i])) return false;
    }
    return ib_write_u8(w, '\'');
}

// The descriptor identifies the registered nested type. The reply
// carries IB_LIST followed by validity, scope and the effective literal.
static bool list_reply(ib_writer *w, ib_string packed, bool local) {
    ib_reader r = {(const uint8_t *)packed.data, packed.size, 0};
    uint32_t count;
    if (!ib_read_u32(&r, &count) || !ib_write_u8(w, IB_LIST) || !ib_write_u8(w, 1) ||
        !ib_write_u8(w, local) || !ib_write_u8(w, '[')) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t valid;
        if ((i && !ib_write(w, ", ", 2)) || !ib_read_u8(&r, &valid)) return false;
        if (!valid) {
            if (!ib_write(w, "NULL", 4)) return false;
        } else {
            uint32_t n;
            if (!ib_read_u32(&r, &n) || n > r.size - r.at || n > (8u << 20) ||
                !list_item(w, (const char *)r.data + r.at, n)) return false;
            r.at += n;
        }
        if (w->size > (8u << 20) + 2) return false;
    }
    return r.at == r.size && ib_write_u8(w, ']');
}

#endif
