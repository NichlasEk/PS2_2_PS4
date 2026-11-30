#pragma once
#include <cstdint>
#include <cstdio>

void preview_begin_sample();
void preview_packet(const uint8_t *packet, uint32_t bytes);
bool preview_present(FILE *log);
