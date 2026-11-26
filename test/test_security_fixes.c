/*
 * P0 安全修复回归测试：
 * - 大 sheet 数写入（ContentTypes / RELS 动态缓冲）
 * - 恶意 varint / record_size / ccolspan / cch
 * - 重复读取（配合 valgrind 验证 0 泄漏）
 * - 模板超长文本填充（可增长输出缓冲）
 */
#include "cxlsb/xlsb_writer.h"
#include "cxlsb/xlsb_reader.h"
#include "cxlsb/template_filler.h"
#include "cxlsb/cell_data.h"
#include "../src/util/varint.h"
#include "../src/format/sheet_parser.h"

#include <zip.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond, msg) do { \
    g_checks++; \
    if (!(cond)) { g_failures++; fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
} while (0)

typedef struct {
    int rows;
    int first_text_len;
    int max_text_len;
    int first_row;
} row_stats_t;

static cxlsb_cell_data_t small_supplier(int row, int col, void* user_data) {
    (void)row;
    (void)user_data;
    if (col == 0) return cxlsb_cell_text("v");
    if (col == 1) return cxlsb_cell_number(1.5);
    return cxlsb_cell_bool(true);
}

static void count_handler(int row, int col_count, cxlsb_cell_data_t* cells, void* user_data) {
    (void)col_count;
    row_stats_t* stats = (row_stats_t*)user_data;
    if (stats->rows == 0 || row < stats->first_row) stats->first_row = row;
    stats->rows++;
    if (cells[0].type == CXLSB_CELL_TEXT && cells[0].value.text) {
        stats->first_text_len = (int)strlen(cells[0].value.text);
    }
    for (int i = 0; i < col_count; i++) {
        if (cells[i].type == CXLSB_CELL_TEXT && cells[i].value.text) {
            int len = (int)strlen(cells[i].value.text);
            if (len > stats->max_text_len) stats->max_text_len = len;
        }
    }
}

/* ---------- varint 边界 ---------- */
static void test_varint_bounds(void) {
    uint8_t endless[8];
    memset(endless, 0x80, sizeof(endless));
    size_t off = 0;
    uint32_t value = 0;
    CHECK(cxlsb_varint_decode_bounded(endless, sizeof(endless), &off, &value) == -1,
          "varint 全 0x80 必须失败");
    CHECK(off == 0, "varint 失败时不推进 offset");

    /* 第 5 字节高位非 0，超出 uint32。 */
    uint8_t overflow[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0x70};
    off = 0;
    CHECK(cxlsb_varint_decode_bounded(overflow, sizeof(overflow), &off, &value) == -1,
          "varint 32 位溢出必须失败");

    /* 正常 5 字节最大值 0xFFFFFFFF。 */
    uint8_t valid[5] = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
    off = 0;
    CHECK(cxlsb_varint_decode_bounded(valid, sizeof(valid), &off, &value) == 5,
          "varint 5 字节合法值应成功");
    CHECK(value == 0xFFFFFFFFu, "varint 5 字节值正确");
    CHECK(off == 5, "varint 成功后 offset 推进");
}

/* ---------- sheet_parser 恶意输入 ---------- */
static void test_sheet_parser_malformed(void) {
    const uint8_t varint_bomb[8] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80};
    cxlsb_sheet_parser* p = cxlsb_sheet_parser_create(varint_bomb, sizeof(varint_bomb), NULL, 0);
    CHECK(p != NULL, "parser 可创建");
    if (p) { CHECK(p->cell_count == 0, "varint bomb 不产生单元格"); cxlsb_sheet_parser_destroy(p); }

    /* type=0, size=0xFFFFFFFF，剩余 0 字节。 */
    const uint8_t huge_size[6] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
    p = cxlsb_sheet_parser_create(huge_size, sizeof(huge_size), NULL, 0);
    CHECK(p != NULL, "parser 可创建(huge size)");
    if (p) { CHECK(p->cell_count == 0, "超大 record_size 被拒绝"); cxlsb_sheet_parser_destroy(p); }

    /* CELL_ST cch 超大：type=6 size=12，cch=0x7FFFFFFF。 */
    const uint8_t huge_cch[14] = {0x06, 0x0C, 0, 0, 0, 0, 0, 0, 0, 0,
                                  0xFF, 0xFF, 0xFF, 0x7F};
    p = cxlsb_sheet_parser_create(huge_cch, sizeof(huge_cch), NULL, 0);
    CHECK(p != NULL, "parser 可创建(huge cch)");
    if (p) { CHECK(p->cell_count == 0, "超大 cch 不分配/不越界"); cxlsb_sheet_parser_destroy(p); }

    /* 截断记录头。 */
    const uint8_t truncated[2] = {0x00, 0x80};
    p = cxlsb_sheet_parser_create(truncated, sizeof(truncated), NULL, 0);
    CHECK(p != NULL, "parser 可创建(truncated)");
    if (p) { CHECK(p->cell_count == 0, "截断头不产生单元格"); cxlsb_sheet_parser_destroy(p); }
}

/* ---------- 大 sheet 数写入 ---------- */
#define BIG_SHEET_COUNT 128

static void test_large_sheet_count(void) {
    const char* path = "/tmp/cxlsb_security_big.xlsb";
    cxlsb_writer_t* writer = cxlsb_writer_create(path);
    CHECK(writer != NULL, "writer 创建");
    if (!writer) return;

    for (int i = 0; i < BIG_SHEET_COUNT; i++) {
        char name[32];
        snprintf(name, sizeof(name), "S%d", i + 1);
        cxlsb_error_t err = cxlsb_writer_write_batch(writer, name, small_supplier, NULL, 3, 3);
        CHECK(err == CXLSB_OK, "多 sheet 写入成功");
        if (err != CXLSB_OK) break;
    }
    CHECK(cxlsb_writer_close(writer) == CXLSB_OK, "多 sheet 关闭成功");
    cxlsb_writer_destroy(writer);

    cxlsb_reader_t* reader = cxlsb_reader_create(path);
    CHECK(reader != NULL, "多 sheet 读取器创建");
    if (reader) {
        CHECK(cxlsb_reader_get_sheet_count(reader) == BIG_SHEET_COUNT, "sheet 数一致");
        row_stats_t stats = {0, 0, 0, 0};
        CHECK(cxlsb_reader_for_each_row(reader, BIG_SHEET_COUNT - 1, count_handler, &stats) == CXLSB_OK,
              "读取最后一个 sheet");
        if (stats.rows != 3) fprintf(stderr, "DEBUG big last sheet rows=%d\n", stats.rows);
        CHECK(stats.rows == 3, "最后一个 sheet 行数");
        cxlsb_reader_destroy(reader);
    }
    unlink(path);
}

/* ---------- 恶意 sheet 读取 ---------- */
static int make_sheet_zip(const char* path, const uint8_t* data, size_t len) {
    int err = 0;
    zip_t* z = zip_open(path, ZIP_CREATE | ZIP_TRUNCATE, &err);
    if (!z) return -1;
    zip_source_t* src = zip_source_buffer(z, data, len, 0);
    if (!src) { zip_discard(z); return -1; }
    if (zip_file_add(z, "xl/worksheets/sheet1.bin", src, ZIP_FL_ENC_UTF_8) < 0) {
        zip_source_free(src);
        zip_discard(z);
        return -1;
    }
    return zip_close(z);
}

static void test_malicious_reader(void) {
    const char* path = "/tmp/cxlsb_security_bad.xlsb";

    /* 1) 截断 varint。 */
    const uint8_t truncated[3] = {0x80, 0x80, 0x80};
    CHECK(make_sheet_zip(path, truncated, sizeof(truncated)) == 0, "构造截断 varint zip");
    cxlsb_reader_t* reader = cxlsb_reader_create(path);
    CHECK(reader != NULL, "读取器创建(truncated)");
    if (reader) {
        row_stats_t stats = {0, 0, 0, 0};
        CHECK(cxlsb_reader_for_each_row(reader, 0, count_handler, &stats) == CXLSB_ERR_INVALID_RECORD,
              "截断 varint 返回 INVALID_RECORD");
        cxlsb_reader_destroy(reader);
    }

    /* 2) 超大 record_size。 */
    const uint8_t huge_size[6] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
    CHECK(make_sheet_zip(path, huge_size, sizeof(huge_size)) == 0, "构造超大 size zip");
    reader = cxlsb_reader_create(path);
    if (reader) {
        row_stats_t stats = {0, 0, 0, 0};
        CHECK(cxlsb_reader_for_each_row(reader, 0, count_handler, &stats) == CXLSB_ERR_INVALID_RECORD,
              "超大 record_size 返回 INVALID_RECORD");
        cxlsb_reader_destroy(reader);
    }

    /* 3) ccolspan=0xFFFFFFFF 的 ROW_HDR：必须在毫秒级返回且不挂死。 */
    uint8_t ccolspan_bomb[32];
    memset(ccolspan_bomb, 0, sizeof(ccolspan_bomb));
    ccolspan_bomb[0] = 0x00;   /* ROW_HDR */
    ccolspan_bomb[1] = 0x1E;   /* size = 30 */
    ccolspan_bomb[14] = 0xFF;
    ccolspan_bomb[15] = 0xFF;
    ccolspan_bomb[16] = 0xFF;
    ccolspan_bomb[17] = 0xFF;
    CHECK(make_sheet_zip(path, ccolspan_bomb, sizeof(ccolspan_bomb)) == 0, "构造 ccolspan bomb zip");
    reader = cxlsb_reader_create(path);
    if (reader) {
        row_stats_t stats = {0, 0, 0, 0};
        clock_t begin = clock();
        cxlsb_error_t err = cxlsb_reader_for_each_row(reader, 0, count_handler, &stats);
        double elapsed = (double)(clock() - begin) / CLOCKS_PER_SEC;
        CHECK(err == CXLSB_OK, "ccolspan bomb 不崩溃（归一化处理）");
        CHECK(stats.rows == 0, "ccolspan bomb 不产生行");
        CHECK(elapsed < 1.0, "ccolspan bomb 快速返回");

        err = cxlsb_reader_read_page(reader, 0, 0, 10, count_handler, &stats);
        CHECK(err == CXLSB_OK, "read_page 处理 ccolspan bomb");

        err = cxlsb_reader_read_page(reader, 0, 0x7FFFFFF0, 100, count_handler, &stats);
        CHECK(err == CXLSB_ERR_LIMIT_EXCEEDED, "read_page 行区间溢出被拒绝");
        cxlsb_reader_destroy(reader);
    }
    unlink(path);
}

/* ---------- 重复读取（valgrind 检查泄漏） ---------- */
static void test_repeated_read(void) {
    const char* path = "/tmp/cxlsb_security_repeat.xlsb";
    cxlsb_writer_t* writer = cxlsb_writer_create(path);
    if (!writer) { CHECK(0, "writer 创建(repeat)"); return; }
    for (int i = 0; i < 3; i++) {
        char name[16];
        snprintf(name, sizeof(name), "R%d", i);
        CHECK(cxlsb_writer_write_batch(writer, name, small_supplier, NULL, 5, 3) == CXLSB_OK,
              "写入 repeat sheet");
    }
    CHECK(cxlsb_writer_close(writer) == CXLSB_OK, "关闭 repeat 文件");
    cxlsb_writer_destroy(writer);

    for (int round = 0; round < 20; round++) {
        cxlsb_reader_t* reader = cxlsb_reader_create(path);
        CHECK(reader != NULL, "重复创建读取器");
        if (!reader) break;
        for (int s = 0; s < 3; s++) {
            row_stats_t stats = {0, 0, 0, 0};
            CHECK(cxlsb_reader_for_each_row(reader, s, count_handler, &stats) == CXLSB_OK,
                  "重复 for_each_row");
            stats.rows = 0;
            CHECK(cxlsb_reader_read_page(reader, s, 0, 2, count_handler, &stats) == CXLSB_OK,
                  "重复 read_page");
        }
        CHECK(cxlsb_reader_start_streaming(reader, 0) == CXLSB_OK, "重复 start_streaming");
        row_stats_t stats = {0, 0, 0, 0};
        while (cxlsb_reader_has_more_rows(reader)) {
            if (cxlsb_reader_read_batch(reader, 2, count_handler, &stats) != CXLSB_OK) break;
        }
        cxlsb_reader_end_streaming(reader);
        cxlsb_reader_destroy(reader);
    }
    unlink(path);
}

/* ---------- 模板超长文本 ---------- */
static const char* find_template(void) {
    static const char* candidates[] = {
        "tests/resources/template/demo_template.xlsb",
        "../tests/resources/template/demo_template.xlsb",
        "../../tests/resources/template/demo_template.xlsb",
        "/disk2/helly_data/code/mixed/xlsb-series/cxlsb/tests/resources/template/demo_template.xlsb"
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], R_OK) == 0) return candidates[i];
    }
    return NULL;
}

static const char* g_long_text = NULL;

static cxlsb_cell_data_t long_text_supplier(int row, int col, void* user_data) {
    (void)row;
    (void)col;
    (void)user_data;
    return cxlsb_cell_text(g_long_text);
}

static void test_template_long_text(void) {
    const char* template_path = find_template();
    if (!template_path) {
        fprintf(stderr, "SKIP: template file not found\n");
        return;
    }

    size_t long_len = 200 * 1024;
    char* long_text = (char*)malloc(long_len + 1);
    CHECK(long_text != NULL, "长文本分配");
    if (!long_text) return;
    memset(long_text, 'A', long_len);
    long_text[long_len] = '\0';
    g_long_text = long_text;

    cxlsb_template_filler_t* filler = cxlsb_template_filler_create(template_path);
    CHECK(filler != NULL, "模板加载");
    if (filler) {
        /* 先读模板首行，填充区域从实际存在的行开始（避免填充到模板范围之外）。 */
        int fill_row = 0;
        cxlsb_reader_t* template_reader = cxlsb_reader_create(template_path);
        if (template_reader) {
            row_stats_t tstats = {0, 0, 0, 0};
            cxlsb_reader_for_each_row(template_reader, 0, count_handler, &tstats);
            if (tstats.rows > 0) fill_row = tstats.first_row;
            cxlsb_reader_destroy(template_reader);
        }

        cxlsb_error_t err = cxlsb_template_filler_fill_index(filler, 0, fill_row, 0,
                                                              long_text_supplier, NULL, 2, 2);
        CHECK(err == CXLSB_OK, "模板填充长文本");
        const char* out_path = "/tmp/cxlsb_security_long.xlsb";
        err = cxlsb_template_filler_save(filler, out_path);
        CHECK(err == CXLSB_OK, "模板保存长文本");
        cxlsb_template_filler_destroy(filler);

        if (err == CXLSB_OK) {
            cxlsb_reader_t* reader = cxlsb_reader_create(out_path);
            CHECK(reader != NULL, "读取长文本输出");
            if (reader) {
                row_stats_t stats = {0, 0, 0, 0};
                CHECK(cxlsb_reader_for_each_row(reader, 0, count_handler, &stats) == CXLSB_OK,
                      "读取长文本 sheet");
                if (stats.max_text_len != (int)long_len)
                    fprintf(stderr, "DEBUG long text rows=%d maxlen=%d expected=%d fill_row=%d\n",
                            stats.rows, stats.max_text_len, (int)long_len, fill_row);
                CHECK(stats.max_text_len == (int)long_len, "长文本完整回读");
                cxlsb_reader_destroy(reader);
            }
            unlink(out_path);
        }
    }

    free(long_text);
    g_long_text = NULL;
}

int main(void) {
    test_varint_bounds();
    test_sheet_parser_malformed();
    test_large_sheet_count();
    test_malicious_reader();
    test_repeated_read();
    test_template_long_text();

    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
