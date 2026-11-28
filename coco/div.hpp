#pragma once

#include <cstdint>


constexpr int32_t div_ceil(uint32_t num, uint32_t den) {
        return (num + den - 1) / den;
    }

constexpr int32_t div_round(uint32_t num, uint32_t den) {
    return (num + (den / 2)) / den;
}
