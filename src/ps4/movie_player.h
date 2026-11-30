#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Takes a writable copy of MOVIE0.PSS. Unsupported inputs use the guest player.
bool playOpeningMovie(std::vector<uint8_t> &stream);
bool readOpeningMovieAudio(int16_t *stereo, unsigned frames);
void publishOpeningMovieFrame(std::vector<uint8_t> &rgba);
bool openingMovieStartPressed();
