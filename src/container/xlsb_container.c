#include "xlsb_container.h"
#include <zip.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

cxlsb_container_t* cxlsb_container_create(const char* path) {
    if (path == NULL) return NULL;
    
    cxlsb_container_t* container = (cxlsb_container_t*)malloc(sizeof(cxlsb_container_t));
    if (container == NULL) return NULL;
    
    container->path = strdup(path);
    if (container->path == NULL) { free(container); return NULL; }
    
    int error = 0;
    container->zip_handle = zip_open(path, ZIP_CREATE | ZIP_TRUNCATE, &error);
    if (container->zip_handle == NULL) {
        free(container->path);
        free(container);
        return NULL;
    }
    
    container->is_open = true;
    container->compression_level = CXLSB_DEFAULT_COMPRESSION_LEVEL;
    return container;
}

void cxlsb_container_set_compression_level(cxlsb_container_t* container, int level) {
    if (container == NULL) return;
    if (level < 0) level = 0;
    if (level > 9) level = 9;
    container->compression_level = level;
}

void cxlsb_container_destroy(cxlsb_container_t* container) {
    if (container != NULL) {
        if (container->is_open && container->zip_handle != NULL) {
            zip_close(container->zip_handle);
        }
        if (container->path != NULL) free(container->path);
        free(container);
    }
}

/*
 * 添加一个 ZIP 条目。
 *
 * 所有权约定：无论成功或失败，data 的所有权都转移给本函数。
 * - 若 data 交给 libzip（zip_source_buffer freep=1），由 libzip 在归档关闭时释放；
 * - 若在交给 libzip 之前失败，本函数负责 free(data)。
 * 因此调用方在调用后不得再 free(data)，也无需在成功路径保存指针。
 */
cxlsb_error_t cxlsb_container_add_entry(cxlsb_container_t* container,
                                          const char* name,
                                          const uint8_t* data,
                                          size_t length) {
    if (container == NULL || name == NULL || data == NULL) {
        free((void*)data);
        return CXLSB_ERR_NULL_PTR;
    }
    if (!container->is_open || container->zip_handle == NULL) {
        free((void*)data);
        return CXLSB_ERR_ZIP_OPEN_FAILED;
    }
    
    zip_source_t* source = zip_source_buffer(container->zip_handle, data, length, 1);
    if (source == NULL) {
        free((void*)data);
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    
    int64_t index = zip_file_add(container->zip_handle, name, source, ZIP_FL_ENC_UTF_8);
    if (index < 0) {
        /* source 持有 data（freep=1），释放 source 即释放 data。 */
        zip_source_free(source);
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    
    uint16_t method = container->compression_level > 0 ? ZIP_CM_DEFLATE : ZIP_CM_STORE;
    if (zip_set_file_compression(container->zip_handle, index, method,
                                 container->compression_level) != 0) {
        /* 条目已加入归档，data 归 libzip 所有；删除条目避免留下无效条目，
         * 不要再由调用方释放 data。 */
        zip_delete(container->zip_handle, index);
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    return CXLSB_OK;
}

cxlsb_error_t cxlsb_container_close(cxlsb_container_t* container) {
    if (container == NULL) return CXLSB_ERR_NULL_PTR;
    if (!container->is_open || container->zip_handle == NULL) return CXLSB_ERR_ZIP_OPEN_FAILED;
    
    int result = zip_close(container->zip_handle);
    if (result != 0) {
        /* zip_close 失败后归档不可再 close；用 zip_discard 释放全部资源，
         * 并把句柄置空，避免 destroy 二次释放。 */
        zip_discard(container->zip_handle);
        container->zip_handle = NULL;
        container->is_open = false;
        return CXLSB_ERR_ZIP_ADD_FAILED;
    }
    
    container->zip_handle = NULL;
    container->is_open = false;
    return CXLSB_OK;
}