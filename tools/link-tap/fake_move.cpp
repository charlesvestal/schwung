// Stand-in for MoveOriginal, for testing link_tap_probe without a Move.
// Uses Ableton's REAL link_audio::Sink, so the queue layout is the library's
// own and not our idea of it. fake_move LAG_BLOCKS [seconds]
//   LAG_BLOCKS  0 = commit, then write the same block to the mailbox
//               1 = the mailbox plays the block committed one earlier
//              -1 = the mailbox is written BEFORE its block is committed
#include <ableton/platforms/Config.hpp>
#include <ableton/link_audio/Sink.hpp>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
using namespace ableton;
extern "C" unsigned char* global_mmap_addr;  // from the stand-in schwung-shim.so
int main(int c, char** v)
{
  const int lag = c > 1 ? atoi(v[1]) : 0, secs = c > 2 ? atoi(v[2]) : 20;
  std::mt19937 g(1);
  std::vector<std::unique_ptr<char[]>> junk;
  for (int i = 0; i < 100000; i++) {
    size_t n = 16 + g() % 1000;
    junk.emplace_back(new char[n]);
    for (size_t k = 0; k < n; k++) junk.back()[k] = (char)g();
  }
  std::vector<std::shared_ptr<link_audio::Sink>> S;
  for (int t = 0; t < 5; t++) {
    S.push_back(std::make_shared<link_audio::Sink>(
      t < 4 ? std::to_string(t + 1) + "-MIDI" : std::string("Main"), 1024, link_audio::Id{}));
    S.back()->setIsConnected(true);
  }
  std::atomic<bool> run{true};
  std::thread net([&] {  // "Link Main": drains in bursts, as on the device
    while (run) {
      for (auto& s : S) { auto r = s->reader(); while (r.retainSlot()) r.releaseSlot(); }
      usleep(90000);
    }
  });
  link::Timeline tl{link::Tempo{120.}, link::Beats{0.}, std::chrono::microseconds(0)};
  int16_t hist[2][256] = {}; int16_t mix[256];
  float ph[4] = {}, lp[4] = {};
  printf("%d\n", getpid()); fflush(stdout);
  timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
  for (long n = 0; n < secs * 345L; n++) {
    int16_t tr[4][256]; float acc[256] = {};
    for (int t = 0; t < 4; t++) for (int i = 0; i < 128; i++) {
      ph[t] += 0.01f * (t + 1); lp[t] += .3f * ((float)(g() % 2000) - 1000 - lp[t]);
      tr[t][2*i] = tr[t][2*i+1] = (int16_t)(2500 * sinf(ph[t]) + 3 * lp[t]);
    }
    for (int i = 0; i < 256; i++) { for (int t = 0; t < 4; t++) acc[i] += tr[t][i]; mix[i] = (int16_t)(acc[i] * .7f); }
    auto put = [&](const int16_t* m) { memcpy(global_mmap_addr + 256, m, 512); };
    if (lag < 0) { put(mix); timespec d{0, 900000}; nanosleep(&d, nullptr); }
    for (int t = 0; t < 5; t++) {
      auto* b = S[t]->retainBuffer(); if (!b) { fprintf(stderr, "queue full\n"); return 1; }
      for (int i = 0; i < 256; i++) b->mSamples[i] = t < 4 ? tr[t][i] : mix[i];
      S[t]->releaseAndCommitBuffer(tl, link_audio::Id{}, n * .0058, 4., 128, 2, 44100);
    }
    if (lag == 0) put(mix); else if (lag > 0) put(hist[(n + 1) % 2 ^ (lag == 1 ? 0 : 0)]);
    memcpy(hist[n % 2], mix, 512);
    next.tv_nsec += 2902494; if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
  }
  run = false; net.join();
}
