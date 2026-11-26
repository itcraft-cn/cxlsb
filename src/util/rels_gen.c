#include "rels_gen.h"
#include "strbuf.h"
#include <stdlib.h>
#include <stdio.h>

cxlsb_error_t cxlsb_rels_gen_root(uint8_t** out, size_t* out_length) {
    if (out == NULL || out_length == NULL) return CXLSB_ERR_INVALID_ARG;
    
    cxlsb_strbuf_t sb;
    cxlsb_error_t err = cxlsb_strbuf_init(&sb, 1024);
    if (err != CXLSB_OK) return err;
    
    err = cxlsb_strbuf_appendf(&sb,
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.bin\"/>\n"
        "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties\" Target=\"docProps/core.xml\"/>\n"
        "<Relationship Id=\"rId3\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/extended-properties\" Target=\"docProps/app.xml\"/>\n"
        "</Relationships>\n");
    if (err != CXLSB_OK) {
        cxlsb_strbuf_dispose(&sb);
        return err;
    }
    
    return cxlsb_strbuf_release(&sb, out, out_length);
}

cxlsb_error_t cxlsb_rels_gen_workbook(int sheet_count, 
                                        bool has_sst,
                                        uint8_t** out, 
                                        size_t* out_length) {
    if (sheet_count < 0 || out == NULL || out_length == NULL) return CXLSB_ERR_INVALID_ARG;
    
    cxlsb_strbuf_t sb;
    /* 每个 sheet relationship 约 150 字节，按数量预估初始容量。 */
    size_t initial = 1024 + (size_t)sheet_count * 192;
    cxlsb_error_t err = cxlsb_strbuf_init(&sb, initial);
    if (err != CXLSB_OK) return err;
    
    err = cxlsb_strbuf_appendf(&sb,
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">\n");
    if (err != CXLSB_OK) goto fail;
    
    int rId = 1;
    
    for (int i = 1; i <= sheet_count; i++) {
        err = cxlsb_strbuf_appendf(&sb,
            "<Relationship Id=\"rId%d\""
            " Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\""
            " Target=\"worksheets/sheet%d.bin\"/>\n", rId, i);
        if (err != CXLSB_OK) goto fail;
        rId++;
    }
    
    err = cxlsb_strbuf_appendf(&sb,
        "<Relationship Id=\"rId%d\""
        " Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\""
        " Target=\"styles.bin\"/>\n", rId);
    if (err != CXLSB_OK) goto fail;
    rId++;
    
    err = cxlsb_strbuf_appendf(&sb,
        "<Relationship Id=\"rId%d\""
        " Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/theme\""
        " Target=\"theme/theme1.xml\"/>\n", rId);
    if (err != CXLSB_OK) goto fail;
    rId++;
    
    if (has_sst) {
        err = cxlsb_strbuf_appendf(&sb,
            "<Relationship Id=\"rId%d\""
            " Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/sharedStrings\""
            " Target=\"sharedStrings.bin\"/>\n", rId);
        if (err != CXLSB_OK) goto fail;
    }
    
    err = cxlsb_strbuf_appendf(&sb, "</Relationships>\n");
    if (err != CXLSB_OK) goto fail;
    
    return cxlsb_strbuf_release(&sb, out, out_length);

fail:
    cxlsb_strbuf_dispose(&sb);
    return err;
}
