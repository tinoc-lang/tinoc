#pragma once

#include <stdint.h>

struct RawExtent
{
    uint32_t width;
    uint32_t height;
};

static inline struct RawExtent create_extent(uint32_t w, uint32_t h)
{
    struct RawExtent e = { .width = w, .height = h };
    return e;
}

static inline uint32_t extent_area(struct RawExtent e)
{
    return e.width * e.height;
}
