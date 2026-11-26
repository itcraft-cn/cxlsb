#include "sst_table.h"
#include "biff12_record_types.h"
#include "../util/varint.h"
#include "../util/utf16.h"
#include "../io/buffer_writer.h"
#include <stdlib.h>
#include <string.h>

static uint32_t hash_string(const char* str) {
    uint32_t hash = 5381;
    while (*str) hash = ((hash << 5) + hash) + (uint8_t)(*str++);
    return hash;
}

cxlsb_sst_table_t* cxlsb_sst_table_create(uint32_t initial_capacity) {
    if (initial_capacity == 0) initial_capacity = 1024;
    
    cxlsb_sst_table_t* table = (cxlsb_sst_table_t*)malloc(sizeof(cxlsb_sst_table_t));
    if (table == NULL) return NULL;
    
    table->entries = (cxlsb_sst_entry_t*)malloc(sizeof(cxlsb_sst_entry_t) * initial_capacity);
    if (table->entries == NULL) { free(table); return NULL; }
    
    table->hash_to_index = (uint32_t*)malloc(sizeof(uint32_t) * initial_capacity * 2);
    if (table->hash_to_index == NULL) { free(table->entries); free(table); return NULL; }
    
    memset(table->hash_to_index, 0xFF, sizeof(uint32_t) * initial_capacity * 2);
    table->capacity = initial_capacity;
    table->count = 0;
    table->total_ref_count = 0;
    table->hash_valid = 1;
    return table;
}

void cxlsb_sst_table_destroy(cxlsb_sst_table_t* table) {
    if (table != NULL) {
        for (uint32_t i = 0; i < table->count; i++) {
            if (table->entries[i].string != NULL) free(table->entries[i].string);
        }
        free(table->entries);
        free(table->hash_to_index);
        free(table);
    }
}

#define SST_EMPTY_SLOT 0xFFFFFFFFu

/* 线性探测查找：命中返回条目下标，未命中返回空槽位置（out_found=false）。 */
static uint32_t sst_table_lookup(const cxlsb_sst_table_t* table, uint32_t hash,
                                 const char* str, int* out_found) {
    uint32_t slots = table->capacity * 2;
    uint32_t slot = hash % slots;
    for (uint32_t probe = 0; probe < slots; probe++) {
        uint32_t index = table->hash_to_index[slot];
        if (index == SST_EMPTY_SLOT) {
            *out_found = 0;
            return slot;
        }
        if (table->entries[index].hash == hash &&
            strcmp(table->entries[index].string, str) == 0) {
            *out_found = 1;
            return index;
        }
        slot++;
        if (slot == slots) slot = 0;
    }
    *out_found = 0;
    return SST_EMPTY_SLOT;
}

/* 重建全部哈希索引；扩容改变取模基数时必须调用。 */
static cxlsb_error_t sst_table_rebuild_hash(cxlsb_sst_table_t* table) {
    uint32_t slots = table->capacity * 2;
    uint32_t* new_hash = (uint32_t*)malloc(sizeof(uint32_t) * slots);
    if (new_hash == NULL) return CXLSB_ERR_NO_MEMORY;
    memset(new_hash, 0xFF, sizeof(uint32_t) * slots);

    for (uint32_t i = 0; i < table->count; i++) {
        uint32_t slot = table->entries[i].hash % slots;
        while (new_hash[slot] != SST_EMPTY_SLOT) {
            slot++;
            if (slot == slots) slot = 0;
        }
        new_hash[slot] = i;
    }

    free(table->hash_to_index);
    table->hash_to_index = new_hash;
    table->hash_valid = 1;
    return CXLSB_OK;
}

static cxlsb_error_t sst_table_ensure_hash(cxlsb_sst_table_t* table) {
    return table->hash_valid ? CXLSB_OK : sst_table_rebuild_hash(table);
}

/* 只扩容存储，不建哈希；读路径加载 SST 时避免为每个字符串建索引。 */
static cxlsb_error_t sst_table_grow_storage(cxlsb_sst_table_t* table) {
    uint32_t new_capacity = table->capacity * 2;
    cxlsb_sst_entry_t* new_entries = (cxlsb_sst_entry_t*)realloc(
        table->entries, sizeof(cxlsb_sst_entry_t) * new_capacity);
    if (new_entries == NULL) return CXLSB_ERR_NO_MEMORY;
    table->entries = new_entries;
    table->capacity = new_capacity;
    table->hash_valid = 0;
    return CXLSB_OK;
}

static cxlsb_error_t sst_table_expand(cxlsb_sst_table_t* table) {
    cxlsb_error_t err = sst_table_grow_storage(table);
    if (err != CXLSB_OK) return err;
    return sst_table_rebuild_hash(table);
}

/* 读取路径：直接接管字符串所有权，不建哈希。 */
cxlsb_error_t cxlsb_sst_table_append_owned(cxlsb_sst_table_t* table, char* str) {
    if (table->count >= table->capacity) {
        cxlsb_error_t err = sst_table_grow_storage(table);
        if (err != CXLSB_OK) { free(str); return err; }
    }
    uint32_t index = table->count;
    table->entries[index].string = str;
    table->entries[index].hash = 0;
    table->entries[index].count = 1;
    table->count++;
    table->total_ref_count++;
    table->hash_valid = 0;
    return CXLSB_OK;
}

uint32_t cxlsb_sst_table_add_string(cxlsb_sst_table_t* table, const char* str) {
    if (str == NULL) return 0;

    cxlsb_error_t hash_err = sst_table_ensure_hash(table);
    if (hash_err != CXLSB_OK) return 0;

    uint32_t hash = hash_string(str);
    int found = 0;
    uint32_t slot = sst_table_lookup(table, hash, str, &found);
    if (found) {
        table->entries[slot].count++;
        table->total_ref_count++;
        return slot;
    }

    if (table->count >= table->capacity) {
        if (sst_table_expand(table) != CXLSB_OK) return 0;
        slot = sst_table_lookup(table, hash, str, &found);
        if (found) {
            table->entries[slot].count++;
            table->total_ref_count++;
            return slot;
        }
    }

    char* copy = strdup(str);
    if (copy == NULL) return 0;

    uint32_t new_index = table->count;
    table->entries[new_index].string = copy;
    table->entries[new_index].hash = hash;
    table->entries[new_index].count = 1;
    table->hash_to_index[slot] = new_index;
    table->count++;
    table->total_ref_count++;
    return new_index;
}

const char* cxlsb_sst_table_get_string(cxlsb_sst_table_t* table, uint32_t index) {
    if (index >= table->count) return NULL;
    return table->entries[index].string;
}

int cxlsb_sst_table_find_string(cxlsb_sst_table_t* table, const char* str) {
    if (str == NULL) return -1;
    if (sst_table_ensure_hash(table) != CXLSB_OK) return -1;
    int found = 0;
    uint32_t index = sst_table_lookup(table, hash_string(str), str, &found);
    return found ? (int)index : -1;
}

uint32_t cxlsb_sst_table_get_count(cxlsb_sst_table_t* table) { return table->count; }
uint32_t cxlsb_sst_table_get_total_count(cxlsb_sst_table_t* table) { return table->total_ref_count; }

cxlsb_error_t cxlsb_sst_table_serialize(cxlsb_sst_table_t* table, cxlsb_biff12_writer_t* writer) {
    cxlsb_error_t err = cxlsb_biff12_writer_write_record_header(writer, BIFF12_BRT_BEGIN_SST, 8);
    if (err != CXLSB_OK) return err;
    cxlsb_buffer_writer_write_int(writer->buffer, table->total_ref_count);
    cxlsb_buffer_writer_write_int(writer->buffer, table->count);
    
    for (uint32_t i = 0; i < table->count; i++) {
        const char* str = table->entries[i].string;
        size_t utf16_len = cxlsb_utf16le_byte_length(str);
        uint32_t sst_item_size = 1 + 4 + utf16_len;
        
        err = cxlsb_biff12_writer_write_record_header(writer, BIFF12_BRT_SST_ITEM, sst_item_size);
        if (err != CXLSB_OK) return err;
        cxlsb_buffer_writer_write_byte(writer->buffer, 0);
        cxlsb_buffer_writer_write_int(writer->buffer, (uint32_t)(utf16_len / 2));
        
        uint8_t* utf16_buf = (uint8_t*)malloc(utf16_len);
        if (utf16_buf == NULL) return CXLSB_ERR_NO_MEMORY;
        cxlsb_utf8_to_utf16le(str, utf16_buf, &utf16_len);
        err = cxlsb_buffer_writer_write_bytes(writer->buffer, utf16_buf, utf16_len);
        free(utf16_buf);
        if (err != CXLSB_OK) return err;
    }
    return cxlsb_biff12_writer_write_empty_record(writer, BIFF12_BRT_END_SST);
}

cxlsb_error_t cxlsb_sst_table_load(cxlsb_sst_table_t* table, const uint8_t* data, size_t len) {
    size_t pos = 0;
    
    while (pos + 2 <= len) {
        uint32_t record_type;
        size_t bytes_read;
        if (cxlsb_varint_decode_at(data + pos, &record_type, &bytes_read) < 0) break;
        pos += bytes_read;
        
        uint32_t record_size;
        if (cxlsb_varint_decode_at(data + pos, &record_size, &bytes_read) < 0) break;
        pos += bytes_read;
        
        if (pos + record_size > len) break;
        
        if (record_type == BIFF12_BRT_SST_ITEM) {
            if (record_size < 5) { pos += record_size; continue; }
            int encoding = data[pos];
            pos++;
            uint32_t str_len = data[pos] | (data[pos+1]<<8) | (data[pos+2]<<16) | (data[pos+3]<<24);
            pos += 4;
            
            if (encoding == 0) {
                /* 一次边界检查后顺序解码，避免逐码元重复校验。 */
                size_t byte_len = (size_t)str_len * 2;
                if (byte_len > record_size - 5) break;

                uint8_t* utf8_buf = (uint8_t*)malloc(byte_len * 3 + 1);
                if (utf8_buf == NULL) return CXLSB_ERR_NO_MEMORY;

                size_t utf8_len = 0;
                const uint8_t* src = data + pos;
                uint32_t i = 0;
                while (i < str_len) {
                    uint32_t cp = (uint32_t)(src[i * 2] | (src[i * 2 + 1] << 8));
                    i++;
                    if (cp >= 0xD800 && cp <= 0xDBFF && i < str_len) {
                        uint32_t lo = (uint32_t)(src[i * 2] | (src[i * 2 + 1] << 8));
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            i++;
                        }
                    }
                    if (cp < 0x80) {
                        utf8_buf[utf8_len++] = (uint8_t)cp;
                    } else if (cp < 0x800) {
                        utf8_buf[utf8_len++] = (uint8_t)(0xC0 | (cp >> 6));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        utf8_buf[utf8_len++] = (uint8_t)(0xE0 | (cp >> 12));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | (cp & 0x3F));
                    } else {
                        utf8_buf[utf8_len++] = (uint8_t)(0xF0 | (cp >> 18));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
                        utf8_buf[utf8_len++] = (uint8_t)(0x80 | (cp & 0x3F));
                    }
                }
                utf8_buf[utf8_len] = '\0';
                cxlsb_error_t append_err = cxlsb_sst_table_append_owned(table, (char*)utf8_buf);
                if (append_err != CXLSB_OK) return append_err;
            }
            pos += str_len * 2;
        } else {
            pos += record_size;
        }
    }
    return CXLSB_OK;
}