#ifndef HOST_LIFECYCLE_ESP_HEAP_CAPS_H
#define HOST_LIFECYCLE_ESP_HEAP_CAPS_H

#include <stddef.h>

/* 与真实 IDF esp_heap_caps.h 同值的能力位；log_stream 懒分配必须使用
 * MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT，测试侧也会断言该组合。 */
#define MALLOC_CAP_8BIT      (1 << 2)
#define MALLOC_CAP_INTERNAL  (1 << 11)
#define MALLOC_CAP_SPIRAM    (1 << 10)

void *heap_caps_malloc(size_t size, unsigned caps);
void heap_caps_free(void *ptr);

#endif
