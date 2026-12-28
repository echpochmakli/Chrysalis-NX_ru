#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace switube::native::pcm {

void setOutputRate(int rate);
int outputRate();
void reset();
void wake();
void setPaused(bool paused);
void setVolume(float volume);
bool enqueue(const std::int16_t* samples, std::size_t frames, const std::atomic<bool>& cancelled,
             const std::function<bool()>& interruptPred = nullptr);
bool drain(const std::atomic<bool>& cancelled);
std::uint32_t positionMs(int rate);
void mix(std::int16_t* samples, std::size_t frames);

}
