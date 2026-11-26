#include "strbuf.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CXLSB_STRBUF_MIN_CAPACITY 64

static cxlsb_error_t strbuf_reserve(cxlsb_strbuf_t* sb, size_t required) {
    /* required 为不含结尾 '\0' 的内容长度，实际容量至少 required + 1。 */
    if (required > (size_t)-1 - 1) return CXLSB_ERR_LIMIT_EXCEEDED;
    size_t needed = required + 1;
    if (needed <= sb->capacity) return CXLSB_OK;
    
    size_t new_capacity = sb->capacity == 0 ? CXLSB_STRBUF_MIN_CAPACITY : sb->capacity;
    while (new_capacity < needed) {
        if (new_capacity > (size_t)-1 / 2) {
            new_capacity = needed;
            break;
        }
        new_capacity *= 2;
    }
    
    char* new_data = (char*)realloc(sb->data, new_capacity);
    if (new_data == NULL) return CXLSB_ERR_NO_MEMORY;
    
    sb->data = new_data;
    sb->capacity = new_capacity;
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_strbuf_init(cxlsb_strbuf_t* sb, size_t initial_capacity) {
    if (sb == NULL) return CXLSB_ERR_NULL_PTR;
    if (initial_capacity < CXLSB_STRBUF_MIN_CAPACITY) {
        initial_capacity = CXLSB_STRBUF_MIN_CAPACITY;
    }
    
    sb->data = (char*)malloc(initial_capacity);
    if (sb->data == NULL) {
        sb->capacity = 0;
        sb->length = 0;
        return CXLSB_ERR_NO_MEMORY;
    }
    sb->data[0] = '\0';
    sb->capacity = initial_capacity;
    sb->length = 0;
    return CXLSB_OK;
}

void cxlsb_strbuf_dispose(cxlsb_strbuf_t* sb) {
    if (sb == NULL) return;
    free(sb->data);
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
}

cxlsb_error_t cxlsb_strbuf_append(cxlsb_strbuf_t* sb, const char* data, size_t length) {
    if (sb == NULL || (data == NULL && length > 0)) return CXLSB_ERR_NULL_PTR;
    if (length == 0) return CXLSB_OK;
    if (length > (size_t)-1 - sb->length) return CXLSB_ERR_LIMIT_EXCEEDED;
    
    cxlsb_error_t err = strbuf_reserve(sb, sb->length + length);
    if (err != CXLSB_OK) return err;
    
    memcpy(sb->data + sb->length, data, length);
    sb->length += length;
    sb->data[sb->length] = '\0';
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_strbuf_appendf(cxlsb_strbuf_t* sb, const char* fmt, ...) {
    if (sb == NULL || fmt == NULL) return CXLSB_ERR_NULL_PTR;
    
    va_list args;
    va_start(args, fmt);
    int needed = vsnprintf(NULL, 0, fmt, args);
    va_end(args);
    if (needed < 0) return CXLSB_ERR_INVALID_ARG;
    
    size_t needed_len = (size_t)needed;
    if (needed_len > (size_t)-1 - sb->length) return CXLSB_ERR_LIMIT_EXCEEDED;
    
    cxlsb_error_t err = strbuf_reserve(sb, sb->length + needed_len);
    if (err != CXLSB_OK) return err;
    
    size_t available = sb->capacity - sb->length;
    va_start(args, fmt);
    int written = vsnprintf(sb->data + sb->length, available, fmt, args);
    va_end(args);
    
    if (written < 0 || (size_t)written >= available) {
        /* 预留逻辑保证不会发生；防御性返回错误而不是留下截断数据。 */
        return CXLSB_ERR_BUFFER_OVERFLOW;
    }
    
    sb->length += (size_t)written;
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_strbuf_release(cxlsb_strbuf_t* sb, uint8_t** out, size_t* out_length) {
    if (sb == NULL || out == NULL || out_length == NULL) return CXLSB_ERR_NULL_PTR;
    *out = (uint8_t*)sb->data;
    *out_length = sb->length;
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
    return CXLSB_OK;
}
