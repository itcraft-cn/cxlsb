#include "sheet_parser.h"
#include "biff12_record_types.h"
#include "../util/utf16.h"
#include "../util/varint.h"
#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* 各记录固定字段的最小长度（BIFF12），不足即视为损坏记录。 */
#define REC_MIN_ROW_HDR     17
#define REC_MIN_CELL_ISST   12
#define REC_MIN_CELL_ST     12
#define REC_MIN_CELL_REAL   16
#define REC_MIN_CELL_RK     12
#define REC_MIN_CELL_BOOL   9
#define REC_MIN_CELL_BLANK  4
#define REC_MIN_MERGE_CELL  16

static uint32_t read_u32_le(const uint8_t* buf, size_t pos) {
    return (uint32_t)buf[pos]
         | ((uint32_t)buf[pos + 1] << 8)
         | ((uint32_t)buf[pos + 2] << 16)
         | ((uint32_t)buf[pos + 3] << 24);
}

static int32_t read_i32_le(const uint8_t* buf, size_t pos) {
    return (int32_t)read_u32_le(buf, pos);
}

static double read_double_le(const uint8_t* buf, size_t pos) {
    double d;
    memcpy(&d, buf + pos, 8);
    return d;
}

static int read_style_index(const uint8_t* buf, size_t offset) {
    return (int)((uint32_t)buf[offset + 4]
               | ((uint32_t)buf[offset + 5] << 8)
               | ((uint32_t)buf[offset + 6] << 16));
}

static double decode_rk(uint32_t rk_value) {
    /* 标准 RK：bit1=fInt，bit0=fX100。 */
    int is_int = (rk_value & 2) != 0;
    int div100 = (rk_value & 1) != 0;
    double value;
    if (is_int) {
        int32_t v = (int32_t)rk_value >> 2;
        value = (double)v;
    } else {
        uint64_t double_bits = ((uint64_t)(rk_value & 0xFFFFFFFCu)) << 32;
        memcpy(&value, &double_bits, 8);
    }
    if (div100) value /= 100.0;
    return value;
}

static cxlsb_cell_info* cell_push(cxlsb_sheet_parser* parser) {
    if (parser->cell_count >= parser->cell_capacity) {
        if (parser->cell_capacity > INT_MAX / 2) return NULL;
        int new_capacity = parser->cell_capacity * 2;
        cxlsb_cell_info* new_cells = (cxlsb_cell_info*)realloc(
            parser->cells, (size_t)new_capacity * sizeof(cxlsb_cell_info));
        if (new_cells == NULL) return NULL;
        parser->cells = new_cells;
        parser->cell_capacity = new_capacity;
    }
    return &parser->cells[parser->cell_count++];
}

static cxlsb_merge_cell* merge_push(cxlsb_sheet_parser* parser) {
    if (parser->merge_count >= parser->merge_capacity) {
        if (parser->merge_capacity > INT_MAX / 2) return NULL;
        int new_capacity = parser->merge_capacity * 2;
        cxlsb_merge_cell* new_merges = (cxlsb_merge_cell*)realloc(
            parser->merges, (size_t)new_capacity * sizeof(cxlsb_merge_cell));
        if (new_merges == NULL) return NULL;
        parser->merges = new_merges;
        parser->merge_capacity = new_capacity;
    }
    return &parser->merges[parser->merge_count++];
}

/* 追加一个文本单元格；分配失败时返回 false（单元格未写入）。 */
static bool push_text_cell(cxlsb_sheet_parser* parser, int row, int col,
                           int style_idx, char* text) {
    cxlsb_cell_info* ci = cell_push(parser);
    if (ci == NULL) {
        free(text);
        return false;
    }
    ci->row = row;
    ci->col = col;
    ci->type = 1;
    ci->style_index = style_idx;
    ci->data.text = text;
    if (col > parser->max_col) parser->max_col = col;
    return true;
}

static bool push_number_cell(cxlsb_sheet_parser* parser, int row, int col,
                             int style_idx, double value) {
    cxlsb_cell_info* ci = cell_push(parser);
    if (ci == NULL) return false;
    ci->row = row;
    ci->col = col;
    ci->type = 2;
    ci->style_index = style_idx;
    ci->data.number = value;
    if (col > parser->max_col) parser->max_col = col;
    return true;
}

static bool push_bool_cell(cxlsb_sheet_parser* parser, int row, int col,
                           int style_idx, int value) {
    cxlsb_cell_info* ci = cell_push(parser);
    if (ci == NULL) return false;
    ci->row = row;
    ci->col = col;
    ci->type = 3;
    ci->style_index = style_idx;
    ci->data.bool_val = value;
    if (col > parser->max_col) parser->max_col = col;
    return true;
}

cxlsb_sheet_parser* cxlsb_sheet_parser_create(const uint8_t* data, size_t len,
                                              const char** sst_strings, int sst_count) {
    cxlsb_sheet_parser* parser = (cxlsb_sheet_parser*)calloc(1, sizeof(cxlsb_sheet_parser));
    if (parser == NULL) return NULL;
    
    parser->cell_capacity = 256;
    parser->cells = (cxlsb_cell_info*)calloc((size_t)parser->cell_capacity, sizeof(cxlsb_cell_info));
    parser->merge_capacity = 16;
    parser->merges = (cxlsb_merge_cell*)calloc((size_t)parser->merge_capacity, sizeof(cxlsb_merge_cell));
    if (parser->cells == NULL || parser->merges == NULL) {
        free(parser->cells);
        free(parser->merges);
        free(parser);
        return NULL;
    }
    
    if (data == NULL || len == 0) return parser;
    if (sst_count < 0) sst_count = 0;
    
    size_t pos = 0;
    int current_row = -1;
    
    while (pos < len) {
        uint32_t record_type = 0;
        uint32_t record_size = 0;
        if (cxlsb_varint_decode_bounded(data, len, &pos, &record_type) < 0) break;
        if (cxlsb_varint_decode_bounded(data, len, &pos, &record_size) < 0) break;
        
        /* size 为无符号；用减法比较，避免 pos + size 整型溢出。 */
        if ((size_t)record_size > len - pos) break;
        size_t record_end = pos + (size_t)record_size;
        
        switch (record_type) {
            case BIFF12_BRT_ROW_HDR:
                if (record_size >= REC_MIN_ROW_HDR) {
                    current_row = read_i32_le(data, pos);
                    if (current_row < 0) current_row = -1;
                    if (current_row > parser->max_row) parser->max_row = current_row;
                }
                break;
            
            case BIFF12_BRT_CELL_ISST: {
                if (record_size < REC_MIN_CELL_ISST) break;
                int col = read_i32_le(data, pos);
                int style_idx = read_style_index(data, pos);
                int32_t sst_idx = read_i32_le(data, pos + 8);
                if (col >= 0 && current_row >= 0 && sst_idx >= 0 && sst_idx < sst_count
                    && sst_strings != NULL && sst_strings[sst_idx] != NULL) {
                    char* text = strdup(sst_strings[sst_idx]);
                    if (text != NULL) push_text_cell(parser, current_row, col, style_idx, text);
                }
                break;
            }
            
            case BIFF12_BRT_CELL_ST: {
                if (record_size < REC_MIN_CELL_ST) break;
                int col = read_i32_le(data, pos);
                int style_idx = read_style_index(data, pos);
                uint32_t cch = read_u32_le(data, pos + 8);
                size_t remaining = (size_t)record_size - REC_MIN_CELL_ST;
                /* cch * 2 用 size_t 并先比较，避免乘法溢出绕过检查。 */
                if (col >= 0 && current_row >= 0 && cch > 0 && (size_t)cch <= remaining / 2) {
                    size_t utf16_bytes = (size_t)cch * 2;
                    char* text = cxlsb_utf16le_to_utf8(data + pos + 12, utf16_bytes);
                    if (text != NULL) push_text_cell(parser, current_row, col, style_idx, text);
                }
                break;
            }

            case BIFF12_BRT_CELL_REAL: {
                if (record_size < REC_MIN_CELL_REAL) break;
                int col = read_i32_le(data, pos);
                int style_idx = read_style_index(data, pos);
                double value = read_double_le(data, pos + 8);
                if (col >= 0 && current_row >= 0)
                    push_number_cell(parser, current_row, col, style_idx, value);
                break;
            }
            
            case BIFF12_BRT_CELL_RK: {
                if (record_size < REC_MIN_CELL_RK) break;
                int col = read_i32_le(data, pos);
                int style_idx = read_style_index(data, pos);
                uint32_t rk_val = read_u32_le(data, pos + 8);
                if (col >= 0 && current_row >= 0)
                    push_number_cell(parser, current_row, col, style_idx, decode_rk(rk_val));
                break;
            }
            
            case BIFF12_BRT_CELL_BOOL: {
                if (record_size < REC_MIN_CELL_BOOL) break;
                int col = read_i32_le(data, pos);
                int style_idx = read_style_index(data, pos);
                int value = data[pos + 8];
                if (col >= 0 && current_row >= 0)
                    push_bool_cell(parser, current_row, col, style_idx, value);
                break;
            }
            
            case BIFF12_BRT_MERGE_CELL: {
                if (record_size < REC_MIN_MERGE_CELL) break;
                int rf = read_i32_le(data, pos);
                int rl = read_i32_le(data, pos + 4);
                int cf = read_i32_le(data, pos + 8);
                int cl = read_i32_le(data, pos + 12);
                cxlsb_merge_cell* mc = merge_push(parser);
                if (mc != NULL) {
                    mc->row_first = rf;
                    mc->row_last = rl;
                    mc->col_first = cf;
                    mc->col_last = cl;
                    if (rl > parser->max_row) parser->max_row = rl;
                    if (cl > parser->max_col) parser->max_col = cl;
                }
                break;
            }
            
            case BIFF12_BRT_CELL_BLANK: {
                if (record_size < REC_MIN_CELL_BLANK) break;
                int col = read_i32_le(data, pos);
                if (col >= 0 && col > parser->max_col) parser->max_col = col;
                break;
            }
            
            default:
                break;
        }
        
        /* 无论分支读了多少，都对齐到记录边界，防止错位后连锁越界。 */
        pos = record_end;
    }
    
    return parser;
}

void cxlsb_sheet_parser_destroy(cxlsb_sheet_parser* parser) {
    if (!parser) return;
    for (int i = 0; i < parser->cell_count; i++) {
        if (parser->cells[i].type == 1 && parser->cells[i].data.text) {
            free(parser->cells[i].data.text);
        }
    }
    free(parser->cells);
    free(parser->merges);
    free(parser);
}
