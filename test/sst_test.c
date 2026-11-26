#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/format/sst_table.h"

int main(void) {
    cxlsb_sst_table_t* table = cxlsb_sst_table_create(4);
    assert(table != NULL);

    char names[500][32];
    uint32_t indexes[500];
    for (int i = 0; i < 500; i++) {
        snprintf(names[i], sizeof(names[i]), "sst-key-%04d", i);
        indexes[i] = cxlsb_sst_table_add_string(table, names[i]);
    }
    assert(cxlsb_sst_table_get_count(table) == 500);

    /* 扩容后必须仍能通过哈希找回全部键（验证 rehash + 探测）。 */
    for (int i = 0; i < 500; i++) {
        int found = cxlsb_sst_table_find_string(table, names[i]);
        assert(found == (int)indexes[i]);
        assert(strcmp(cxlsb_sst_table_get_string(table, indexes[i]), names[i]) == 0);
    }

    /* 重复键必须返回同一下标，只增加引用计数。 */
    uint32_t before = cxlsb_sst_table_get_total_count(table);
    uint32_t dup_index = cxlsb_sst_table_add_string(table, names[123]);
    assert(dup_index == indexes[123]);
    assert(cxlsb_sst_table_get_total_count(table) == before + 1);
    assert(cxlsb_sst_table_get_count(table) == 500);

    /* 空串参与哈希与探测。 */
    uint32_t empty1 = cxlsb_sst_table_add_string(table, "");
    uint32_t empty2 = cxlsb_sst_table_add_string(table, "");
    assert(empty1 == empty2);
    assert(cxlsb_sst_table_find_string(table, "") == (int)empty1);

    assert(cxlsb_sst_table_find_string(table, "not-present") == -1);

    cxlsb_sst_table_destroy(table);
    printf("sst_test: OK\n");
    return 0;
}
