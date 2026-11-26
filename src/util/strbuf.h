#ifndef CXLSB_STRBUF_H
#define CXLSB_STRBUF_H

#include <stddef.h>
#include <stdint.h>
#include "cxlsb/error_codes.h"

/* 可增长字符串缓冲区：用于生成 XML/RELS 等大小随条目数增长的文本。
 * data 始终以 '\0' 结尾，length 不含结尾 '\0'。 */
typedef struct cxlsb_strbuf {
    char* data;
    size_t length;
    size_t capacity;
} cxlsb_strbuf_t;

cxlsb_error_t cxlsb_strbuf_init(cxlsb_strbuf_t* sb, size_t initial_capacity);

void cxlsb_strbuf_dispose(cxlsb_strbuf_t* sb);

/* 按 printf 格式追加；容量不足时自动增长，绝不截断。 */
cxlsb_error_t cxlsb_strbuf_appendf(cxlsb_strbuf_t* sb, const char* fmt, ...);

/* 追加原始字节。 */
cxlsb_error_t cxlsb_strbuf_append(cxlsb_strbuf_t* sb, const char* data, size_t length);

/* 转义释放所有权：调用方得到 malloc 的 null 结尾缓冲与长度（不含 '\0'）。 */
cxlsb_error_t cxlsb_strbuf_release(cxlsb_strbuf_t* sb, uint8_t** out, size_t* out_length);

#endif /* CXLSB_STRBUF_H */
