#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cts/export.h"

CTS_BEGIN_DECLS

/* 只读字节视图。
 *
 * 永远是**借用**：不拥有内存，不释放。约定为「在产生它的那次调用/回调返回前有效」，
 * 需要保留必须自己复制（公共接口里凡涉及异步的都单独写明了存活到哪个回调返回）。
 */
typedef struct cts_bytes {
    const uint8_t* data;
    size_t size;
} cts_bytes;

/* 可写字节视图。同样是借用。 */
typedef struct cts_mut_bytes {
    uint8_t* data;
    size_t size;
} cts_mut_bytes;

CTS_END_DECLS
