#ifndef CXLSB_VARINT_H
#define CXLSB_VARINT_H

#include <stdint.h>
#include <stddef.h>

#define CXLSB_VARINT_MAX_BYTES 5

int cxlsb_varint_encode(uint32_t value, uint8_t* out);

int cxlsb_varint_decode(const uint8_t* buffer, size_t offset, uint32_t* out_value);

/**
 * 带边界与字节数上限的 varint 解码（最多 5 字节）。
 * 成功返回读取字节数（1-5），并推进 *offset；
 * 失败（越界/未终止/超长）返回 -1，*offset 与 *out_value 不变。
 */
int cxlsb_varint_decode_bounded(const uint8_t* buffer, size_t length,
                                size_t* offset, uint32_t* out_value);

int cxlsb_varint_size(uint32_t value);

int cxlsb_varint_decode_at(const uint8_t* buffer, uint32_t* out_value, size_t* bytes_read);

#endif /* CXLSB_VARINT_H */