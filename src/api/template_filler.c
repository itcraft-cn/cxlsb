#include "cxlsb/template_filler.h"
#include "cxlsb/cell_data.h"
#include "../format/sheet_parser.h"
#include "../format/sst_table.h"
#include "../format/biff12_writer.h"
#include "../format/limits.h"
#include "../io/buffer_writer.h"
#include "../util/varint.h"
#include "../util/utf16.h"
#include <zip.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct cxlsb_template_filler {
    zip_t* template_zip;
    cxlsb_sheet_parser** sheets;
    cxlsb_sst_table_t* sst;
    cxlsb_fill_result_t* fill_results;
    char** sheet_names;
    int sheet_count;
    int* sheet_data_lens;
    uint8_t** sheet_datas;
    int fill_applied;
};

/* 单个 ZIP 条目的解压上限，防止 ZIP bomb 耗尽内存。 */
#define CXLSB_MAX_ENTRY_SIZE (256u * 1024u * 1024u)

static uint8_t* load_entry(zip_t* zip, const char* name, size_t* len) {
    *len = 0;
    zip_file_t* f = zip_fopen(zip, name, 0);
    if (!f) return NULL;
    zip_stat_t st;
    if (zip_stat(zip, name, 0, &st) != 0 || st.size > CXLSB_MAX_ENTRY_SIZE) {
        zip_fclose(f);
        return NULL;
    }
    size_t alloc = st.size == 0 ? 1 : (size_t)st.size;
    uint8_t* data = malloc(alloc);
    if (!data) {
        zip_fclose(f);
        return NULL;
    }
    zip_int64_t n = zip_fread(f, data, st.size);
    zip_fclose(f);
    if (n < 0 || (zip_uint64_t)n != st.size) {
        free(data);
        return NULL;
    }
    *len = (size_t)st.size;
    return data;
}

static int copy_entry(zip_t* src, zip_t* dst, const char* name) {
    size_t len = 0;
    uint8_t* data = load_entry(src, name, &len);
    if (!data) return -1;
    
    zip_source_t* src_buf = zip_source_buffer(dst, data, len, 1);
    if (!src_buf) {
        free(data);
        return -1;
    }
    /* zip_source_buffer(freep=1) 成功后 data 归 source 所有；
     * add 失败时 zip_source_free 会释放 data，不能再次 free。 */
    if (zip_file_add(dst, name, src_buf, ZIP_FL_ENC_UTF_8) < 0) {
        zip_source_free(src_buf);
        return -1;
    }
    return 0;
}

/* 追加一段已经生成好的自有缓冲；成功后所有权归 libzip。 */
static int add_owned_entry(zip_t* zip, const char* name, uint8_t* data, size_t len) {
    if (!data) return -1;
    zip_source_t* src = zip_source_buffer(zip, data, len, 1);
    if (!src) {
        free(data);
        return -1;
    }
    if (zip_file_add(zip, name, src, ZIP_FL_ENC_UTF_8) < 0) {
        zip_source_free(src);
        return -1;
    }
    return 0;
}

static cxlsb_error_t write_cell_isst(cxlsb_buffer_writer_t* w, int col, int xf_id, int sst_idx) {
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(7, hdr);
    int slen = cxlsb_varint_encode(12, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)col)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)(xf_id & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 8) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 16) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    return cxlsb_buffer_writer_write_int(w, (uint32_t)sst_idx);
}

static cxlsb_error_t write_cell_real(cxlsb_buffer_writer_t* w, int col, int xf_id, double val) {
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(4, hdr);
    int slen = cxlsb_varint_encode(16, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)col)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)(xf_id & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 8) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 16) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    return cxlsb_buffer_writer_write_double(w, val);
}

static cxlsb_error_t write_cell_rk(cxlsb_buffer_writer_t* w, int col, int xf_id, double val) {
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(2, hdr);
    int slen = cxlsb_varint_encode(12, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)col)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)(xf_id & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 8) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 16) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    
    int32_t iv = (int32_t)val;
    uint32_t rk = ((uint32_t)iv << 2) | 0x02;
    return cxlsb_buffer_writer_write_int(w, rk);
}

/* 整数且 |n| < 2^29 用 RK，否则用 Real。 */
static cxlsb_error_t write_cell_number(cxlsb_buffer_writer_t* w, int col, int xf_id, double val) {
    if (val >= -536870912.0 && val <= 536870911.0 && val == (double)(int32_t)val) {
        return write_cell_rk(w, col, xf_id, val);
    }
    return write_cell_real(w, col, xf_id, val);
}

static cxlsb_error_t write_cell_bool(cxlsb_buffer_writer_t* w, int col, int xf_id, int val) {
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(9, hdr);
    int slen = cxlsb_varint_encode(9, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)col)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)(xf_id & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 8) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, (uint8_t)((xf_id >> 16) & 0xFF))) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    return cxlsb_buffer_writer_write_byte(w, val ? 1 : 0);
}

static cxlsb_error_t write_row_hdr(cxlsb_buffer_writer_t* w, int row, int col_count) {
    int num_spans = (col_count > 0) ? ((col_count - 1) / 1024 + 1) : 1;
    int record_size = 17 + num_spans * 8;
    
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(0, hdr);
    int slen = cxlsb_varint_encode((uint32_t)record_size, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)row)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, 0)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0x0E)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0x01)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_byte(w, 0)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)num_spans)) != CXLSB_OK) return err;
    
    for (int seg = 0; seg < num_spans; seg++) {
        uint32_t mic = (uint32_t)(seg * 1024);
        uint32_t mac = mic + 1023;
        if (mac >= (uint32_t)col_count) mac = col_count > 0 ? (uint32_t)(col_count - 1) : 0;
        if ((err = cxlsb_buffer_writer_write_int(w, mic)) != CXLSB_OK) return err;
        if ((err = cxlsb_buffer_writer_write_int(w, mac)) != CXLSB_OK) return err;
    }
    return CXLSB_OK;
}

static cxlsb_error_t write_ws_dim(cxlsb_buffer_writer_t* w, int r1, int r2, int c1, int c2) {
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(148, hdr);
    int slen = cxlsb_varint_encode(16, hdr + hlen);
    cxlsb_error_t err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen));
    if (err != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)r1)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)r2)) != CXLSB_OK) return err;
    if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)c1)) != CXLSB_OK) return err;
    return cxlsb_buffer_writer_write_int(w, (uint32_t)c2);
}

static size_t write_sst_item(uint8_t* buf, int* pos, const char* str) {
    size_t utf16_len = cxlsb_utf16le_byte_length(str);
    uint8_t* utf16 = utf16_len > 0 ? (uint8_t*)malloc(utf16_len) : NULL;
    if (utf16_len > 0 && !utf16) return 0;
    if (utf16_len > 0) {
        size_t actual = utf16_len;
        cxlsb_utf8_to_utf16le(str, utf16, &actual);
        utf16_len = actual;
    }
    
    size_t item_size = 1 + 4 + utf16_len;
    
    uint8_t hdr[10];
    int hlen = cxlsb_varint_encode(19, hdr);
    int slen = cxlsb_varint_encode((uint32_t)item_size, hdr + hlen);
    memcpy(buf + *pos, hdr, hlen + slen);
    *pos += hlen + slen;
    
    buf[(*pos)++] = 0;
    uint32_t sl = (uint32_t)(utf16_len / 2);
    memcpy(buf + *pos, &sl, 4);
    *pos += 4;
    
    if (utf16_len > 0) {
        memcpy(buf + *pos, utf16, utf16_len);
        *pos += (int)utf16_len;
    }
    
    free(utf16);
    return (size_t)(hlen + slen) + item_size;
}

cxlsb_template_filler_t* cxlsb_template_filler_create(const char* template_path) {
    int err;
    zip_t* zip = zip_open(template_path, ZIP_RDONLY, &err);
    if (!zip) return NULL;
    
    cxlsb_template_filler_t* filler = calloc(1, sizeof(cxlsb_template_filler_t));
    filler->template_zip = zip;
    filler->fill_applied = 0;
    
    size_t sst_len;
    uint8_t* sst_data = load_entry(zip, "xl/sharedStrings.bin", &sst_len);
    if (sst_data) {
        filler->sst = cxlsb_sst_table_create(256);
        cxlsb_sst_table_load(filler->sst, sst_data, sst_len);
        free(sst_data);
    } else {
        filler->sst = cxlsb_sst_table_create(256);
    }
    
    size_t wb_len;
    uint8_t* wb_data = load_entry(zip, "xl/workbook.bin", &wb_len);
    if (wb_data) {
        int sheet_count = 0;
        for (size_t i = 0; i + 1 < wb_len; i++) {
            if (wb_data[i] == 133 && wb_data[i+1] == 0x01) {
                sheet_count++;
            }
        }
        filler->sheet_count = sheet_count > 0 ? sheet_count : 1;
        filler->sheet_names = calloc(filler->sheet_count, sizeof(char*));
        filler->sheets = calloc(filler->sheet_count, sizeof(cxlsb_sheet_parser*));
        filler->sheet_datas = calloc(filler->sheet_count, sizeof(uint8_t*));
        filler->sheet_data_lens = calloc(filler->sheet_count, sizeof(int));
        filler->fill_results = calloc(filler->sheet_count, sizeof(cxlsb_fill_result_t));
        
        for (int i = 0; i < filler->sheet_count; i++) {
            char name[32];
            snprintf(name, sizeof(name), "Sheet%d", i + 1);
            filler->sheet_names[i] = strdup(name);
        }
        free(wb_data);
    }
    
    for (int i = 0; i < filler->sheet_count; i++) {
        char path[64];
        snprintf(path, sizeof(path), "xl/worksheets/sheet%d.bin", i + 1);
        size_t len;
        uint8_t* data = load_entry(zip, path, &len);
        if (data) {
            filler->sheet_datas[i] = data;
            filler->sheet_data_lens[i] = len;
            
            int sst_count = cxlsb_sst_table_get_count(filler->sst);
            const char** sst_strings = malloc(sst_count * sizeof(char*));
            for (int j = 0; j < sst_count; j++) {
                sst_strings[j] = cxlsb_sst_table_get_string(filler->sst, j);
            }
            
            filler->sheets[i] = cxlsb_sheet_parser_create(data, len, sst_strings, sst_count);
            free(sst_strings);
        }
    }
    
    return filler;
}

void cxlsb_template_filler_destroy(cxlsb_template_filler_t* filler) {
    if (!filler) return;
    
    for (int i = 0; i < filler->sheet_count; i++) {
        if (filler->sheets[i]) cxlsb_sheet_parser_destroy(filler->sheets[i]);
        if (filler->sheet_names[i]) free(filler->sheet_names[i]);
        if (filler->sheet_datas[i]) free(filler->sheet_datas[i]);
        if (filler->fill_results[i].sst_indices) free(filler->fill_results[i].sst_indices);
        if (filler->fill_results[i].xf_indices) free(filler->fill_results[i].xf_indices);
        if (filler->fill_results[i].cell_types) free(filler->fill_results[i].cell_types);
        if (filler->fill_results[i].numbers) free(filler->fill_results[i].numbers);
    }
    free(filler->sheets);
    free(filler->sheet_names);
    free(filler->sheet_datas);
    free(filler->sheet_data_lens);
    free(filler->fill_results);
    
    if (filler->sst) cxlsb_sst_table_destroy(filler->sst);
    if (filler->template_zip) zip_close(filler->template_zip);
    
    free(filler);
}

int cxlsb_template_filler_get_sheet_count(cxlsb_template_filler_t* filler) {
    return filler ? filler->sheet_count : 0;
}

const char* cxlsb_template_filler_get_sheet_name(cxlsb_template_filler_t* filler, int sheet_index) {
    if (!filler || sheet_index < 0 || sheet_index >= filler->sheet_count) return NULL;
    return filler->sheet_names[sheet_index];
}

int cxlsb_template_filler_find_marker_row(cxlsb_template_filler_t* filler,
                                          int sheet_index,
                                          const char* marker) {
    if (!filler || sheet_index < 0 || sheet_index >= filler->sheet_count) return -1;
    if (!filler->sheets[sheet_index]) return -1;
    
    cxlsb_sheet_parser* parser = filler->sheets[sheet_index];
    for (int i = 0; i < parser->cell_count; i++) {
        cxlsb_cell_info* ci = &parser->cells[i];
        if (ci->type == 1 && ci->data.text) {
            if (strcmp(ci->data.text, marker) == 0) {
                return ci->row;
            }
        }
    }
    return -1;
}

int cxlsb_template_filler_find_marker_col(cxlsb_template_filler_t* filler,
                                          int sheet_index,
                                          const char* marker) {
    if (!filler || sheet_index < 0 || sheet_index >= filler->sheet_count) return -1;
    if (!filler->sheets[sheet_index]) return -1;
    
    cxlsb_sheet_parser* parser = filler->sheets[sheet_index];
    for (int i = 0; i < parser->cell_count; i++) {
        cxlsb_cell_info* ci = &parser->cells[i];
        if (ci->type == 1 && ci->data.text) {
            if (strcmp(ci->data.text, marker) == 0) {
                return ci->col;
            }
        }
    }
    return -1;
}

cxlsb_error_t cxlsb_template_filler_fill_index(cxlsb_template_filler_t* filler,
                                                int sheet_index,
                                                int start_row,
                                                int start_col,
                                                cxlsb_cell_supplier_fn supplier,
                                                void* user_data,
                                                int row_count,
                                                int col_count) {
    if (!filler) return CXLSB_ERR_NULL_PTR;
    if (sheet_index < 0 || sheet_index >= filler->sheet_count) return CXLSB_ERR_INVALID_ARG;
    if (!supplier) return CXLSB_ERR_NULL_PTR;
    
    cxlsb_fill_result_t* result = &filler->fill_results[sheet_index];

    /* 重复填充时先释放上一轮缓冲。 */
    free(result->sst_indices);
    free(result->xf_indices);
    free(result->cell_types);
    free(result->numbers);
    result->sst_indices = NULL;
    result->xf_indices = NULL;
    result->cell_types = NULL;
    result->numbers = NULL;

    size_t count = (size_t)row_count * (size_t)col_count;
    result->start_row = start_row;
    result->start_col = start_col;
    result->row_count = row_count;
    result->col_count = col_count;
    result->sst_indices = malloc(count * sizeof(int));
    result->xf_indices = malloc(count * sizeof(int));
    result->cell_types = malloc(count * sizeof(int));
    result->numbers = malloc(count * sizeof(double));
    if (!result->sst_indices || !result->xf_indices || !result->cell_types || !result->numbers) {
        free(result->sst_indices);
        free(result->xf_indices);
        free(result->cell_types);
        free(result->numbers);
        result->sst_indices = NULL;
        result->xf_indices = NULL;
        result->cell_types = NULL;
        result->numbers = NULL;
        return CXLSB_ERR_NO_MEMORY;
    }
    
    for (int r = 0; r < row_count; r++) {
        for (int c = 0; c < col_count; c++) {
            cxlsb_cell_data_t cell = supplier(r, c, user_data);
            size_t idx = (size_t)r * (size_t)col_count + (size_t)c;
            
            result->sst_indices[idx] = -1;
            result->xf_indices[idx] = cell.style_index;
            result->cell_types[idx] = cell.type;
            result->numbers[idx] = 0.0;

            switch (cell.type) {
                case CXLSB_CELL_TEXT:
                    result->sst_indices[idx] = cxlsb_sst_table_add_string(filler->sst, cell.value.text);
                    break;
                case CXLSB_CELL_NUMBER:
                case CXLSB_CELL_DATE:
                    result->numbers[idx] = cell.value.number;
                    break;
                case CXLSB_CELL_BOOL:
                    result->numbers[idx] = cell.value.boolean ? 1.0 : 0.0;
                    break;
                default:
                    break;
            }
        }
    }
    
    filler->fill_applied = 1;
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_template_filler_fill_marker(cxlsb_template_filler_t* filler,
                                                 int sheet_index,
                                                 const char* marker,
                                                 cxlsb_cell_supplier_fn supplier,
                                                 void* user_data,
                                                 int row_count,
                                                 int col_count) {
    int marker_row = cxlsb_template_filler_find_marker_row(filler, sheet_index, marker);
    int marker_col = cxlsb_template_filler_find_marker_col(filler, sheet_index, marker);
    
    if (marker_row < 0 || marker_col < 0) {
        return CXLSB_ERR_MARKER_NOT_FOUND;
    }
    
    return cxlsb_template_filler_fill_index(filler, sheet_index, marker_row, marker_col,
                                            supplier, user_data, row_count, col_count);
}

static uint8_t* copy_sheet_data(cxlsb_template_filler_t* filler, int sheet_index, size_t* out_len) {
    *out_len = 0;
    if (filler->sheet_datas[sheet_index] == NULL) return NULL;
    size_t len = (size_t)filler->sheet_data_lens[sheet_index];
    if (len == 0) return NULL;
    uint8_t* data = (uint8_t*)malloc(len);
    if (data == NULL) return NULL;
    memcpy(data, filler->sheet_datas[sheet_index], len);
    *out_len = len;
    return data;
}

static uint8_t* generate_filled_sheet(cxlsb_template_filler_t* filler,
                                       int sheet_index,
                                       size_t* out_len) {
    cxlsb_sheet_parser* parser = filler->sheets[sheet_index];
    cxlsb_fill_result_t* result = &filler->fill_results[sheet_index];
    
    if (!parser || result->row_count == 0 || parser->cell_count == 0) {
        return copy_sheet_data(filler, sheet_index, out_len);
    }
    
    *out_len = 0;
    int start_row = parser->cells[0].row;
    int max_row = parser->max_row;
    if (result->start_row + result->row_count - 1 > max_row) {
        max_row = result->start_row + result->row_count - 1;
    }
    
    int min_col = parser->cells[0].col;
    int max_col = parser->max_col;
    if (result->start_col + result->col_count - 1 > max_col) {
        max_col = result->start_col + result->col_count - 1;
    }
    if (result->start_col < min_col) {
        min_col = result->start_col;
    }
    
    /* 底层维度限制：与批量/流式写入使用同一策略（模板填充也受控）。 */
    cxlsb_sheet_limits_t limits;
    if (cxlsb_sheet_limits_begin(max_col + 1, &limits) != CXLSB_OK) return NULL;
    int actual_rows = 0;
    if (cxlsb_sheet_limits_rows(&limits, 0, max_row + 1, &actual_rows) != CXLSB_OK) return NULL;
    max_row = actual_rows > 0 ? actual_rows - 1 : 0;
    max_col = cxlsb_sheet_limits_columns(&limits) - 1;
    if (max_col < min_col || max_row < start_row) return NULL;

    int num_rows = max_row - start_row + 1;
    int num_cols = max_col - min_col + 1;
    /* 仅作为初始容量；buffer_writer 会在每次写入前确保容量并按需增长。 */
    size_t estimated_size = 128
        + (size_t)num_rows * ((size_t)50 + (size_t)num_cols * 20)
        + (size_t)parser->cell_count * 20
        + (size_t)parser->merge_count * 20;
    if (estimated_size < 1024) estimated_size = 1024;
    
    cxlsb_buffer_writer_t* w = cxlsb_buffer_writer_create(estimated_size);
    if (w == NULL) return NULL;
    
    cxlsb_error_t err = CXLSB_OK;
    uint8_t begin_sheet[] = {0x81, 0x01, 0x00};
    uint8_t wsprop[] = {0x93, 0x01, 0x17, 0xC9, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    uint8_t wsview_block[] = {
        0x85, 0x01, 0x00,
        0x89, 0x01, 0x1E, 
        0xDC, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x40, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x98, 0x01, 0x24, 0x03, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x06, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x07, 0x00,
        0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
        0x8A, 0x01, 0x00,
        0x86, 0x01, 0x00
    };
    uint8_t wsfmt[] = {0xE5, 0x03, 0x0C, 0x00, 0x09, 0x00, 0x00, 0x08, 0x00,
                       0x0E, 0x01, 0x00, 0x00, 0x00, 0x00};
    uint8_t begin_sheet_data[] = {0x91, 0x01, 0x00};
    uint8_t end_sheet_data[] = {0x92, 0x01, 0x00};
    uint8_t end_sheet[] = {0x82, 0x01, 0x00};
    
    if ((err = cxlsb_buffer_writer_write_bytes(w, begin_sheet, sizeof(begin_sheet))) != CXLSB_OK) goto fail;
    if ((err = cxlsb_buffer_writer_write_bytes(w, wsprop, sizeof(wsprop))) != CXLSB_OK) goto fail;
    if ((err = write_ws_dim(w, start_row, max_row, min_col, max_col)) != CXLSB_OK) goto fail;
    if ((err = cxlsb_buffer_writer_write_bytes(w, wsview_block, sizeof(wsview_block))) != CXLSB_OK) goto fail;
    if ((err = cxlsb_buffer_writer_write_bytes(w, wsfmt, sizeof(wsfmt))) != CXLSB_OK) goto fail;
    if ((err = cxlsb_buffer_writer_write_bytes(w, begin_sheet_data, sizeof(begin_sheet_data))) != CXLSB_OK) goto fail;
    
    for (int row = start_row; row <= max_row; row++) {
        if ((err = write_row_hdr(w, row, max_col + 1)) != CXLSB_OK) goto fail;
        
        /* Preserve template cells for rows outside fill region. */
        if (row < result->start_row || row >= result->start_row + result->row_count) {
            for (int i = 0; i < parser->cell_count; i++) {
                cxlsb_cell_info* ci = &parser->cells[i];
                if (ci->row == row && ci->col >= min_col && ci->col <= max_col) {
                    if (ci->type == 1) {
                        int sst_idx = cxlsb_sst_table_find_string(filler->sst, ci->data.text);
                        if (sst_idx >= 0) {
                            if ((err = write_cell_isst(w, ci->col, ci->style_index, sst_idx)) != CXLSB_OK) goto fail;
                        }
                    } else if (ci->type == 2) {
                        if ((err = write_cell_number(w, ci->col, ci->style_index, ci->data.number)) != CXLSB_OK) goto fail;
                    }
                }
            }
        }
        
        /* Write fill data for rows in fill region. */
        if (row >= result->start_row && row < result->start_row + result->row_count
            && result->start_col <= max_col) {
            int data_row = row - result->start_row;
            int fill_end = result->start_col + result->col_count - 1;
            if (fill_end > max_col) fill_end = max_col;
            for (int col = result->start_col; col <= fill_end; col++) {
                int data_col = col - result->start_col;
                int idx = data_row * result->col_count + data_col;
                
                switch (result->cell_types[idx]) {
                    case CXLSB_CELL_TEXT:
                        if (result->sst_indices[idx] >= 0) {
                            if ((err = write_cell_isst(w, col,
                                    result->xf_indices[idx], result->sst_indices[idx])) != CXLSB_OK) goto fail;
                        }
                        break;
                    case CXLSB_CELL_NUMBER:
                    case CXLSB_CELL_DATE:
                        if ((err = write_cell_number(w, col,
                                result->xf_indices[idx], result->numbers[idx])) != CXLSB_OK) goto fail;
                        break;
                    case CXLSB_CELL_BOOL:
                        if ((err = write_cell_bool(w, col,
                                result->xf_indices[idx], result->numbers[idx] != 0.0)) != CXLSB_OK) goto fail;
                        break;
                    default:
                        /* 空白单元格不生成记录。 */
                        break;
                }
            }
        }
    }
    
    if ((err = cxlsb_buffer_writer_write_bytes(w, end_sheet_data, sizeof(end_sheet_data))) != CXLSB_OK) goto fail;
    
    if (parser->merge_count > 0) {
        uint8_t hdr[10];
        int hlen = cxlsb_varint_encode(177, hdr);
        int slen = cxlsb_varint_encode(4, hdr + hlen);
        if ((err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen))) != CXLSB_OK) goto fail;
        if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)parser->merge_count)) != CXLSB_OK) goto fail;
        
        for (int i = 0; i < parser->merge_count; i++) {
            cxlsb_merge_cell* mc = &parser->merges[i];
            hlen = cxlsb_varint_encode(176, hdr);
            slen = cxlsb_varint_encode(16, hdr + hlen);
            if ((err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen))) != CXLSB_OK) goto fail;
            if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)mc->row_first)) != CXLSB_OK) goto fail;
            if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)mc->row_last)) != CXLSB_OK) goto fail;
            if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)mc->col_first)) != CXLSB_OK) goto fail;
            if ((err = cxlsb_buffer_writer_write_int(w, (uint32_t)mc->col_last)) != CXLSB_OK) goto fail;
        }
        
        hlen = cxlsb_varint_encode(178, hdr);
        slen = cxlsb_varint_encode(0, hdr + hlen);
        if ((err = cxlsb_buffer_writer_write_bytes(w, hdr, (size_t)(hlen + slen))) != CXLSB_OK) goto fail;
    }
    
    if ((err = cxlsb_buffer_writer_write_bytes(w, end_sheet, sizeof(end_sheet))) != CXLSB_OK) goto fail;
    
    {
        size_t length = cxlsb_buffer_writer_get_length(w);
        uint8_t* sheet = (uint8_t*)malloc(length == 0 ? 1 : length);
        if (sheet == NULL) { err = CXLSB_ERR_NO_MEMORY; goto fail; }
        memcpy(sheet, cxlsb_buffer_writer_get_buffer(w), length);
        cxlsb_buffer_writer_destroy(w);
        *out_len = length;
        return sheet;
    }
    
fail:
    cxlsb_buffer_writer_destroy(w);
    *out_len = 0;
    return NULL;
}

cxlsb_error_t cxlsb_template_filler_save(cxlsb_template_filler_t* filler,
                                          const char* output_path) {
    if (!filler || !output_path) return CXLSB_ERR_NULL_PTR;
    
    int err;
    zip_t* out = zip_open(output_path, ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (!out) return CXLSB_ERR_FILE_OPEN_FAILED;
    
    const char* static_entries[] = {
        "[Content_Types].xml",
        "_rels/.rels",
        "docProps/app.xml",
        "docProps/core.xml",
        "xl/_rels/workbook.bin.rels",
        "xl/styles.bin",
        "xl/theme/theme1.xml",
        "xl/workbook.bin"
    };
    
    for (size_t i = 0; i < sizeof(static_entries) / sizeof(static_entries[0]); i++) {
        if (copy_entry(filler->template_zip, out, static_entries[i]) != 0) {
            zip_discard(out);
            return CXLSB_ERR_ZIP_ADD_FAILED;
        }
    }
    
    uint32_t total_cnt = cxlsb_sst_table_get_count(filler->sst);
    size_t sst_estimated = 11 + 3;
    for (uint32_t i = 0; i < total_cnt; i++) {
        const char* str = cxlsb_sst_table_get_string(filler->sst, i);
        if (str) {
            size_t utf16_len = cxlsb_utf16le_byte_length(str);
            sst_estimated += 10 + 1 + 4 + utf16_len;
        }
    }
    if (sst_estimated < 1024) sst_estimated = 1024;
    
    uint8_t* new_sst = (uint8_t*)malloc(sst_estimated);
    if (!new_sst) {
        zip_discard(out);
        return CXLSB_ERR_NO_MEMORY;
    }
    int sst_pos = 0;
    
    uint8_t sst_begin[] = {0x9F, 0x01, 0x08};
    memcpy(new_sst + sst_pos, sst_begin, 3);
    sst_pos += 3;
    
    uint32_t total_ref = cxlsb_sst_table_get_total_count(filler->sst);
    memcpy(new_sst + sst_pos, &total_ref, 4);
    memcpy(new_sst + sst_pos + 4, &total_cnt, 4);
    sst_pos += 8;
    
    for (uint32_t i = 0; i < total_cnt; i++) {
        write_sst_item(new_sst, &sst_pos, cxlsb_sst_table_get_string(filler->sst, i));
    }
    
    uint8_t sst_end[] = {0xA0, 0x01, 0x00};
    memcpy(new_sst + sst_pos, sst_end, 3);
    sst_pos += 3;
    
    if (add_owned_entry(out, "xl/sharedStrings.bin", new_sst, (size_t)sst_pos) != 0) {
        zip_discard(out);
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    
    for (int i = 0; i < filler->sheet_count; i++) {
        char path[64];
        snprintf(path, sizeof(path), "xl/worksheets/sheet%d.bin", i + 1);
        
        size_t sheet_len = 0;
        uint8_t* sheet_data = generate_filled_sheet(filler, i, &sheet_len);
        if (sheet_data == NULL || sheet_len == 0) {
            free(sheet_data);
            zip_discard(out);
            return CXLSB_ERR_TEMPLATE_LOAD_FAILED;
        }
        if (add_owned_entry(out, path, sheet_data, sheet_len) != 0) {
            zip_discard(out);
            return CXLSB_ERR_ZIP_ADD_FAILED;
        }
    }
    
    if (zip_close(out) != 0) {
        /* zip_close 失败后归档处于未定义状态，用 zip_discard 释放资源。 */
        zip_discard(out);
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    return CXLSB_OK;
}