#include "cxlsb/xlsb_reader.h"
#include "cxlsb/cell_data.h"
#include "cxlsb/limits.h"
#include "../container/xlsb_container_reader.h"
#include "../format/biff12_record_types.h"
#include "../io/buffer_reader.h"
#include "../util/varint.h"
#include "../util/utf16.h"
#include "../format/sst_table.h"
#include <stdlib.h>
#include <string.h>

/* 单行 ROW_HDR 允许的最大列区间段数（Excel 全列也只有 16 段）。 */
#define CXLSB_MAX_COLSPANS 65536
#define CXLSB_ROW_HDR_FIXED_SIZE 17
#define CXLSB_CELL_ISST_MIN_SIZE 12
#define CXLSB_CELL_ST_MIN_SIZE   12
#define CXLSB_CELL_REAL_MIN_SIZE 16
#define CXLSB_CELL_RK_MIN_SIZE   12
#define CXLSB_CELL_BOOL_MIN_SIZE 9

/* 标准 RK：bit1=fInt，bit0=fX100，其余 30 位为数值或 f64 高 32 位。 */
static double decode_rk(uint32_t rk) {
    int is_int = (rk & 0x02) != 0;
    int div100 = (rk & 0x01) != 0;
    if (is_int) {
        int32_t v = (int32_t)rk >> 2;
        return div100 ? (double)v / 100.0 : (double)v;
    }
    uint64_t bits = ((uint64_t)(rk & 0xFFFFFFFC)) << 32;
    double value;
    memcpy(&value, &bits, sizeof(double));
    return div100 ? value / 100.0 : value;
}

struct cxlsb_reader {
    cxlsb_container_reader_t* container;
    cxlsb_sst_table_t* sst;
    uint32_t sheet_count;
    cxlsb_buffer_reader_t* stream;
    bool streaming_mode;
    bool end_of_data;
    uint32_t current_row;
    int col_count;
    uint32_t first_col;
    cxlsb_cell_data_t* pending_cells;
    bool cells_ready;
};

/*
 * 读取一条记录的 varint 头（type, size），并校验 size 不超过剩余字节。
 * 成功时把位置移到记录体起点；*next 为下一条记录的起点。
 */
static cxlsb_error_t read_record_header(cxlsb_buffer_reader_t* reader,
                                        uint32_t* out_type, uint32_t* out_size,
                                        size_t* out_next) {
    if (reader == NULL || out_type == NULL || out_size == NULL || out_next == NULL)
        return CXLSB_ERR_NULL_PTR;
    
    const uint8_t* buf = cxlsb_buffer_reader_get_buffer(reader);
    size_t pos = cxlsb_buffer_reader_get_position(reader);
    size_t length = pos + cxlsb_buffer_reader_get_remaining(reader);
    size_t offset = pos;
    
    uint32_t type = 0;
    uint32_t size = 0;
    if (cxlsb_varint_decode_bounded(buf, length, &offset, &type) < 0)
        return CXLSB_ERR_INVALID_RECORD;
    if (cxlsb_varint_decode_bounded(buf, length, &offset, &size) < 0)
        return CXLSB_ERR_INVALID_RECORD;
    /* size 无符号，使用减法避免 offset + size 溢出。 */
    if ((size_t)size > length - offset)
        return CXLSB_ERR_INVALID_RECORD;
    
    *out_type = type;
    *out_size = size;
    *out_next = offset + (size_t)size;
    cxlsb_buffer_reader_set_position(reader, offset);
    return CXLSB_OK;
}

/*
 * 解析 ROW_HDR 记录体，算出 first_col / 列数。
 * 任何越界或不合理值都归一化为 col_count=0（后续单元格会被忽略），
 * 保证不产生超大分配或超长循环。
 */
static cxlsb_error_t parse_row_header(cxlsb_buffer_reader_t* reader, uint32_t record_size,
                                      uint32_t* out_row, uint32_t* out_first_col,
                                      int* out_col_count) {
    *out_row = 0;
    *out_first_col = 0;
    *out_col_count = 0;
    
    if (record_size < CXLSB_ROW_HDR_FIXED_SIZE) return CXLSB_ERR_INVALID_RECORD;
    
    uint32_t row = cxlsb_buffer_reader_read_int(reader);
    *out_row = row;
    cxlsb_buffer_reader_read_int(reader);    /* ixfe */
    cxlsb_buffer_reader_read_short(reader);  /* miyRw */
    cxlsb_buffer_reader_read_byte(reader);   /* flags 1 */
    cxlsb_buffer_reader_read_byte(reader);   /* flags 2 */
    cxlsb_buffer_reader_read_byte(reader);   /* flags 3 */
    uint32_t ccolspan = cxlsb_buffer_reader_read_int(reader);
    
    /* 每个 column span 占 8 字节，记录体必须容得下。 */
    size_t span_bytes = (size_t)record_size - CXLSB_ROW_HDR_FIXED_SIZE;
    if (ccolspan > CXLSB_MAX_COLSPANS || (size_t)ccolspan > span_bytes / 8)
        return CXLSB_ERR_INVALID_RECORD;
    
    uint32_t first_col = 0;
    uint32_t last_col = 0;
    for (uint32_t span = 0; span < ccolspan; span++) {
        uint32_t mic = cxlsb_buffer_reader_read_int(reader);
        uint32_t mac = cxlsb_buffer_reader_read_int(reader);
        if (span == 0) first_col = mic;
        if (span + 1 == ccolspan) last_col = mac;
    }
    
    /* 无 span 或列区间非法时不分配单元格数组。 */
    if (ccolspan == 0 || first_col > last_col || last_col >= CXLSB_MAX_COLUMNS)
        return CXLSB_OK;
    
    *out_row = row;
    *out_first_col = first_col;
    *out_col_count = (int)(last_col - first_col + 1);
    return CXLSB_OK;
}

/* 释放一行单元格中的文本并释放数组本身。 */
static void free_cells(cxlsb_cell_data_t* cells, int col_count) {
    if (cells == NULL) return;
    for (int i = 0; i < col_count; i++) {
        if (cells[i].type == CXLSB_CELL_TEXT && cells[i].value.text != NULL) {
            free((void*)cells[i].value.text);
        }
    }
    free(cells);
}

/* 从记录体读取 UTF-16 文本；失败时不产生泄漏并返回 NULL。 */
static char* read_st_text(cxlsb_buffer_reader_t* reader, uint32_t record_size,
                          uint32_t str_len) {
    if (str_len == 0) return NULL;
    size_t utf16_len = (size_t)str_len * 2;
    /* 记录体至少要有 cch 字段(12) + 文本字节。 */
    if (record_size < CXLSB_CELL_ST_MIN_SIZE) return NULL;
    if (utf16_len > (size_t)record_size - CXLSB_CELL_ST_MIN_SIZE) return NULL;
    
    uint8_t* utf16_buf = (uint8_t*)malloc(utf16_len);
    if (utf16_buf == NULL) return NULL;
    
    cxlsb_error_t err = cxlsb_buffer_reader_read_bytes(reader, utf16_buf, utf16_len);
    if (err != CXLSB_OK) {
        free(utf16_buf);
        return NULL;
    }
    
    char* str = cxlsb_utf16le_to_utf8(utf16_buf, utf16_len);
    free(utf16_buf);
    return str;
}

cxlsb_reader_t* cxlsb_reader_create(const char* path) {
    if (path == NULL) return NULL;
    
    cxlsb_reader_t* reader = (cxlsb_reader_t*)malloc(sizeof(cxlsb_reader_t));
    if (reader == NULL) return NULL;
    
    reader->container = cxlsb_container_reader_create(path);
    if (reader->container == NULL) { free(reader); return NULL; }
    
    reader->sst = NULL;
    reader->sheet_count = cxlsb_container_reader_get_sheet_count(reader->container);
    reader->stream = NULL;
    reader->streaming_mode = false;
    reader->current_row = 0;
    reader->col_count = 0;
    reader->first_col = 0;
    reader->pending_cells = NULL;
    reader->cells_ready = false;
    
    if (cxlsb_container_reader_has_sst(reader->container)) {
        cxlsb_buffer_reader_t* sst_stream = cxlsb_container_reader_get_sst_stream(reader->container);
        if (sst_stream != NULL) {
            reader->sst = cxlsb_sst_table_create(1024);
            if (reader->sst != NULL) {
                while (cxlsb_buffer_reader_has_remaining(sst_stream, 1)) {
                    uint32_t type, size;
                    size_t next;
                    if (read_record_header(sst_stream, &type, &size, &next) != CXLSB_OK) break;
                    
                    if (type == BIFF12_BRT_SST_ITEM && size >= 5) {
                        cxlsb_buffer_reader_read_byte(sst_stream);
                        uint32_t str_len = cxlsb_buffer_reader_read_int(sst_stream);
                        size_t utf16_len = (size_t)str_len * 2;
                        if (str_len > 0 && utf16_len <= (size_t)size - 5) {
                            uint8_t* utf16_buf = (uint8_t*)malloc(utf16_len);
                            if (utf16_buf != NULL) {
                                if (cxlsb_buffer_reader_read_bytes(sst_stream, utf16_buf, utf16_len) == CXLSB_OK) {
                                    char* str = cxlsb_utf16le_to_utf8(utf16_buf, utf16_len);
                                    if (str != NULL) {
                                        cxlsb_sst_table_add_string(reader->sst, str);
                                        free(str);
                                    }
                                }
                                free(utf16_buf);
                            }
                        }
                    }
                    cxlsb_buffer_reader_set_position(sst_stream, next);
                }
            }
            cxlsb_buffer_reader_destroy(sst_stream);
        }
    }
    return reader;
}

void cxlsb_reader_destroy(cxlsb_reader_t* reader) {
    if (reader != NULL) {
        if (reader->streaming_mode && reader->stream != NULL) {
            cxlsb_buffer_reader_destroy(reader->stream);
        }
        if (reader->pending_cells != NULL) {
            free_cells(reader->pending_cells, reader->col_count);
        }
        if (reader->sst) cxlsb_sst_table_destroy(reader->sst);
        if (reader->container) cxlsb_container_reader_destroy(reader->container);
        free(reader);
    }
}

int cxlsb_reader_get_sheet_count(cxlsb_reader_t* reader) {
    return reader == NULL ? -1 : (int)reader->sheet_count;
}

cxlsb_error_t cxlsb_reader_for_each_row(cxlsb_reader_t* reader, int sheet_index, cxlsb_row_handler_fn handler, void* user_data) {
    if (reader == NULL || handler == NULL) return CXLSB_ERR_NULL_PTR;
    if (sheet_index < 0 || (uint32_t)sheet_index >= reader->sheet_count) return CXLSB_ERR_INVALID_SHEET_INDEX;
    
    cxlsb_buffer_reader_t* sheet_stream = cxlsb_container_reader_get_sheet_stream(reader->container, sheet_index);
    if (sheet_stream == NULL) return CXLSB_ERR_ZIP_ENTRY_NOT_FOUND;
    
    cxlsb_error_t result = CXLSB_OK;
    uint32_t current_row = 0;
    int col_count = 0;
    uint32_t first_col = 0;
    cxlsb_cell_data_t* cells = NULL;
    bool cells_ready = false;
    
    while (cxlsb_buffer_reader_has_remaining(sheet_stream, 1)) {
        uint32_t type, size;
        size_t next;
        cxlsb_error_t err = read_record_header(sheet_stream, &type, &size, &next);
        if (err != CXLSB_OK) { result = err; break; }
        
        if (type == BIFF12_BRT_END_SHEET_DATA) {
            if (cells_ready && cells != NULL && col_count > 0) {
                handler(current_row, col_count, cells, user_data);
            }
            free_cells(cells, col_count);
            cells = NULL;
            break;
        }
        if (type == BIFF12_BRT_BEGIN_SHEET_DATA) {
            cxlsb_buffer_reader_set_position(sheet_stream, next);
            continue;
        }
        
        if (type == BIFF12_BRT_ROW_HDR) {
            if (cells != NULL && cells_ready && col_count > 0) {
                handler(current_row, col_count, cells, user_data);
            }
            free_cells(cells, col_count);
            cells = NULL;
            cells_ready = false;
            
            uint32_t row = 0;
            err = parse_row_header(sheet_stream, size, &row, &first_col, &col_count);
            if (err != CXLSB_OK) {
                if (err == CXLSB_ERR_INVALID_RECORD) {
                    /* 损坏的 ROW_HDR：归一化并跳过该记录，而非中断整个读取。 */
                    col_count = 0;
                    err = CXLSB_OK;
                } else {
                    result = err;
                    break;
                }
            }
            current_row = row;
            if (col_count > 0) {
                cells = (cxlsb_cell_data_t*)malloc(sizeof(cxlsb_cell_data_t) * (size_t)col_count);
                if (cells == NULL) { result = CXLSB_ERR_NO_MEMORY; break; }
                for (int i = 0; i < col_count; i++) cells[i] = cxlsb_cell_blank();
            }
        } else if (type == BIFF12_BRT_CELL_REAL && cells != NULL) {
            if (size < CXLSB_CELL_REAL_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            double val = cxlsb_buffer_reader_read_double(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count) 
                cells[col - first_col] = cxlsb_cell_number(val);
        } else if (type == BIFF12_BRT_CELL_RK && cells != NULL) {
            if (size < CXLSB_CELL_RK_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t rk = cxlsb_buffer_reader_read_int(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count)
                cells[col - first_col] = cxlsb_cell_number(decode_rk(rk));
        } else if (type == BIFF12_BRT_CELL_ISST && cells != NULL) {
            if (size < CXLSB_CELL_ISST_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t sst_idx = cxlsb_buffer_reader_read_int(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count && reader->sst != NULL) {
                const char* str = cxlsb_sst_table_get_string(reader->sst, sst_idx);
                if (str != NULL) {
                    char* copy = strdup(str);
                    if (copy != NULL) cells[col - first_col] = cxlsb_cell_text(copy);
                }
            }
        } else if (type == BIFF12_BRT_CELL_ST && cells != NULL) {
            if (size < CXLSB_CELL_ST_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t str_len = cxlsb_buffer_reader_read_int(sheet_stream);
            char* str = read_st_text(sheet_stream, size, str_len);
            if (str != NULL) {
                if (col >= first_col && col - first_col < (uint32_t)col_count) {
                    cells[col - first_col] = cxlsb_cell_text(str);
                } else {
                    free(str);
                }
            }
        } else if (type == BIFF12_BRT_CELL_BOOL && cells != NULL) {
            if (size < CXLSB_CELL_BOOL_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint8_t val = cxlsb_buffer_reader_read_byte(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count) 
                cells[col - first_col] = cxlsb_cell_bool(val != 0);
        }
        
        /* 一律对齐到记录边界，避免分支漏读后错位。 */
        cxlsb_buffer_reader_set_position(sheet_stream, next);
    }
    
    /* 文件在行中间截断/缺少 END_SHEET_DATA 时也不能泄漏。 */
    free_cells(cells, col_count);
    cxlsb_buffer_reader_destroy(sheet_stream);
    return result;
}

cxlsb_error_t cxlsb_reader_read_page(cxlsb_reader_t* reader, int sheet_index,
                                      int start_row, int row_count,
                                      cxlsb_row_handler_fn handler, void* user_data) {
    if (reader == NULL || handler == NULL) return CXLSB_ERR_NULL_PTR;
    if (sheet_index < 0 || (uint32_t)sheet_index >= reader->sheet_count) return CXLSB_ERR_INVALID_SHEET_INDEX;
    if (start_row < 0 || row_count <= 0) return CXLSB_ERR_INVALID_ARG;
    /* 用减法比较，避免 start_row + row_count 溢出绕过上限。 */
    if (start_row > CXLSB_MAX_ROWS || row_count > CXLSB_MAX_ROWS - start_row)
        return CXLSB_ERR_LIMIT_EXCEEDED;
    
    cxlsb_buffer_reader_t* sheet_stream = cxlsb_container_reader_get_sheet_stream(reader->container, sheet_index);
    if (sheet_stream == NULL) return CXLSB_ERR_ZIP_ENTRY_NOT_FOUND;
    
    cxlsb_error_t result = CXLSB_OK;
    uint32_t current_row = 0;
    int col_count = 0;
    uint32_t first_col = 0;
    cxlsb_cell_data_t* cells = NULL;
    bool cells_ready = false;
    int rows_processed = 0;
    uint32_t end_row = (uint32_t)start_row + (uint32_t)row_count;
    
    while (cxlsb_buffer_reader_has_remaining(sheet_stream, 1) && rows_processed < row_count) {
        uint32_t type, size;
        size_t next;
        cxlsb_error_t err = read_record_header(sheet_stream, &type, &size, &next);
        if (err != CXLSB_OK) { result = err; break; }
        
        if (type == BIFF12_BRT_END_SHEET_DATA) {
            if (cells != NULL && cells_ready && col_count > 0) {
                if (current_row >= (uint32_t)start_row && current_row < end_row) {
                    handler(current_row, col_count, cells, user_data);
                    rows_processed++;
                }
            }
            free_cells(cells, col_count);
            cells = NULL;
            break;
        }
        if (type == BIFF12_BRT_BEGIN_SHEET_DATA) {
            cxlsb_buffer_reader_set_position(sheet_stream, next);
            continue;
        }
        
        if (type == BIFF12_BRT_ROW_HDR) {
            if (cells != NULL) {
                if (cells_ready && col_count > 0
                    && current_row >= (uint32_t)start_row && current_row < end_row) {
                    handler(current_row, col_count, cells, user_data);
                    rows_processed++;
                }
                free_cells(cells, col_count);
                cells = NULL;
            }
            cells_ready = false;
            
            uint32_t row = 0;
            err = parse_row_header(sheet_stream, size, &row, &first_col, &col_count);
            if (err != CXLSB_OK) {
                if (err == CXLSB_ERR_INVALID_RECORD) {
                    col_count = 0;
                    err = CXLSB_OK;
                } else {
                    result = err;
                    break;
                }
            }
            current_row = row;
            if (col_count > 0) {
                cells = (cxlsb_cell_data_t*)malloc(sizeof(cxlsb_cell_data_t) * (size_t)col_count);
                if (cells == NULL) { result = CXLSB_ERR_NO_MEMORY; break; }
                for (int i = 0; i < col_count; i++) cells[i] = cxlsb_cell_blank();
            }
        } else if (type == BIFF12_BRT_CELL_REAL && cells != NULL) {
            if (size < CXLSB_CELL_REAL_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            double val = cxlsb_buffer_reader_read_double(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count) 
                cells[col - first_col] = cxlsb_cell_number(val);
        } else if (type == BIFF12_BRT_CELL_RK && cells != NULL) {
            if (size < CXLSB_CELL_RK_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t rk = cxlsb_buffer_reader_read_int(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count)
                cells[col - first_col] = cxlsb_cell_number(decode_rk(rk));
        } else if (type == BIFF12_BRT_CELL_ISST && cells != NULL) {
            if (size < CXLSB_CELL_ISST_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t sst_idx = cxlsb_buffer_reader_read_int(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count && reader->sst != NULL) {
                const char* str = cxlsb_sst_table_get_string(reader->sst, sst_idx);
                if (str != NULL) {
                    char* copy = strdup(str);
                    if (copy != NULL) cells[col - first_col] = cxlsb_cell_text(copy);
                }
            }
        } else if (type == BIFF12_BRT_CELL_ST && cells != NULL) {
            if (size < CXLSB_CELL_ST_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint32_t str_len = cxlsb_buffer_reader_read_int(sheet_stream);
            char* str = read_st_text(sheet_stream, size, str_len);
            if (str != NULL) {
                if (col >= first_col && col - first_col < (uint32_t)col_count) {
                    cells[col - first_col] = cxlsb_cell_text(str);
                } else {
                    free(str);
                }
            }
        } else if (type == BIFF12_BRT_CELL_BOOL && cells != NULL) {
            if (size < CXLSB_CELL_BOOL_MIN_SIZE) { result = CXLSB_ERR_INVALID_RECORD; break; }
            cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(sheet_stream);
            cxlsb_buffer_reader_read_int(sheet_stream);
            uint8_t val = cxlsb_buffer_reader_read_byte(sheet_stream);
            if (col >= first_col && col - first_col < (uint32_t)col_count) 
                cells[col - first_col] = cxlsb_cell_bool(val != 0);
        }
        
        cxlsb_buffer_reader_set_position(sheet_stream, next);
    }
    
    free_cells(cells, col_count);
    cxlsb_buffer_reader_destroy(sheet_stream);
    return result;
}

cxlsb_error_t cxlsb_reader_start_streaming(cxlsb_reader_t* reader, int sheet_index) {
    if (reader == NULL) return CXLSB_ERR_NULL_PTR;
    if (sheet_index < 0 || (uint32_t)sheet_index >= reader->sheet_count) return CXLSB_ERR_INVALID_SHEET_INDEX;
    if (reader->streaming_mode) return CXLSB_ERR_INVALID_ARG;
    
    reader->stream = cxlsb_container_reader_get_sheet_stream(reader->container, sheet_index);
    if (reader->stream == NULL) return CXLSB_ERR_ZIP_ENTRY_NOT_FOUND;
    
    reader->streaming_mode = true;
    reader->end_of_data = false;
    reader->current_row = 0;
    reader->col_count = 0;
    reader->first_col = 0;
    reader->pending_cells = NULL;
    reader->cells_ready = false;
    
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_reader_read_batch(cxlsb_reader_t* reader, int batch_size,
                                       cxlsb_row_handler_fn handler, void* user_data) {
    if (reader == NULL || handler == NULL) return CXLSB_ERR_NULL_PTR;
    if (!reader->streaming_mode || reader->stream == NULL) return CXLSB_ERR_INVALID_ARG;
    if (batch_size <= 0) return CXLSB_ERR_INVALID_ARG;
    
    int rows_processed = 0;
    
    while (cxlsb_buffer_reader_has_remaining(reader->stream, 1) && rows_processed < batch_size) {
        uint32_t type, size;
        size_t next;
        cxlsb_error_t err = read_record_header(reader->stream, &type, &size, &next);
        if (err != CXLSB_OK) return err;
        
        if (type == BIFF12_BRT_END_SHEET_DATA) {
            if (reader->pending_cells != NULL && reader->cells_ready && reader->col_count > 0) {
                handler(reader->current_row, reader->col_count, reader->pending_cells, user_data);
                rows_processed++;
            }
            free_cells(reader->pending_cells, reader->col_count);
            reader->pending_cells = NULL;
            reader->cells_ready = false;
            reader->end_of_data = true;
            break;
        }
        if (type == BIFF12_BRT_BEGIN_SHEET_DATA) {
            cxlsb_buffer_reader_set_position(reader->stream, next);
            continue;
        }
        
        if (type == BIFF12_BRT_ROW_HDR) {
            if (reader->pending_cells != NULL && reader->cells_ready && reader->col_count > 0) {
                handler(reader->current_row, reader->col_count, reader->pending_cells, user_data);
                rows_processed++;
            }
            free_cells(reader->pending_cells, reader->col_count);
            reader->pending_cells = NULL;
            reader->cells_ready = false;
            
            uint32_t row = 0;
            err = parse_row_header(reader->stream, size, &row, &reader->first_col, &reader->col_count);
            if (err != CXLSB_OK) {
                if (err == CXLSB_ERR_INVALID_RECORD) {
                    reader->col_count = 0;
                } else {
                    return err;
                }
            }
            reader->current_row = row;
            if (reader->col_count > 0) {
                reader->pending_cells = (cxlsb_cell_data_t*)malloc(
                    sizeof(cxlsb_cell_data_t) * (size_t)reader->col_count);
                if (reader->pending_cells == NULL) return CXLSB_ERR_NO_MEMORY;
                for (int i = 0; i < reader->col_count; i++) reader->pending_cells[i] = cxlsb_cell_blank();
            }
        } else if (type == BIFF12_BRT_CELL_REAL && reader->pending_cells != NULL) {
            if (size < CXLSB_CELL_REAL_MIN_SIZE) return CXLSB_ERR_INVALID_RECORD;
            reader->cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(reader->stream);
            cxlsb_buffer_reader_read_int(reader->stream);
            double val = cxlsb_buffer_reader_read_double(reader->stream);
            if (col >= reader->first_col && col - reader->first_col < (uint32_t)reader->col_count) 
                reader->pending_cells[col - reader->first_col] = cxlsb_cell_number(val);
        } else if (type == BIFF12_BRT_CELL_RK && reader->pending_cells != NULL) {
            if (size < CXLSB_CELL_RK_MIN_SIZE) return CXLSB_ERR_INVALID_RECORD;
            reader->cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(reader->stream);
            cxlsb_buffer_reader_read_int(reader->stream);
            uint32_t rk = cxlsb_buffer_reader_read_int(reader->stream);
            if (col >= reader->first_col && col - reader->first_col < (uint32_t)reader->col_count)
                reader->pending_cells[col - reader->first_col] = cxlsb_cell_number(decode_rk(rk));
        } else if (type == BIFF12_BRT_CELL_ISST && reader->pending_cells != NULL) {
            if (size < CXLSB_CELL_ISST_MIN_SIZE) return CXLSB_ERR_INVALID_RECORD;
            reader->cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(reader->stream);
            cxlsb_buffer_reader_read_int(reader->stream);
            uint32_t sst_idx = cxlsb_buffer_reader_read_int(reader->stream);
            if (col >= reader->first_col && col - reader->first_col < (uint32_t)reader->col_count && reader->sst != NULL) {
                const char* str = cxlsb_sst_table_get_string(reader->sst, sst_idx);
                if (str != NULL) {
                    char* copy = strdup(str);
                    if (copy != NULL) reader->pending_cells[col - reader->first_col] = cxlsb_cell_text(copy);
                }
            }
        } else if (type == BIFF12_BRT_CELL_ST && reader->pending_cells != NULL) {
            if (size < CXLSB_CELL_ST_MIN_SIZE) return CXLSB_ERR_INVALID_RECORD;
            reader->cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(reader->stream);
            cxlsb_buffer_reader_read_int(reader->stream);
            uint32_t str_len = cxlsb_buffer_reader_read_int(reader->stream);
            char* str = read_st_text(reader->stream, size, str_len);
            if (str != NULL) {
                if (col >= reader->first_col && col - reader->first_col < (uint32_t)reader->col_count) {
                    reader->pending_cells[col - reader->first_col] = cxlsb_cell_text(str);
                } else {
                    free(str);
                }
            }
        } else if (type == BIFF12_BRT_CELL_BOOL && reader->pending_cells != NULL) {
            if (size < CXLSB_CELL_BOOL_MIN_SIZE) return CXLSB_ERR_INVALID_RECORD;
            reader->cells_ready = true;
            uint32_t col = cxlsb_buffer_reader_read_int(reader->stream);
            cxlsb_buffer_reader_read_int(reader->stream);
            uint8_t val = cxlsb_buffer_reader_read_byte(reader->stream);
            if (col >= reader->first_col && col - reader->first_col < (uint32_t)reader->col_count) 
                reader->pending_cells[col - reader->first_col] = cxlsb_cell_bool(val != 0);
        }
        
        cxlsb_buffer_reader_set_position(reader->stream, next);
    }
    
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_reader_end_streaming(cxlsb_reader_t* reader) {
    if (reader == NULL) return CXLSB_ERR_NULL_PTR;
    if (!reader->streaming_mode) return CXLSB_ERR_INVALID_ARG;
    
    free_cells(reader->pending_cells, reader->col_count);
    reader->pending_cells = NULL;
    
    if (reader->stream != NULL) {
        cxlsb_buffer_reader_destroy(reader->stream);
        reader->stream = NULL;
    }
    
    reader->streaming_mode = false;
    return CXLSB_OK;
}

int cxlsb_reader_get_current_row(cxlsb_reader_t* reader) {
    if (reader == NULL || !reader->streaming_mode) return -1;
    return (int)reader->current_row;
}

bool cxlsb_reader_has_more_rows(cxlsb_reader_t* reader) {
    if (reader == NULL || !reader->streaming_mode || reader->stream == NULL || reader->end_of_data) return false;
    return cxlsb_buffer_reader_has_remaining(reader->stream, 1);
}
