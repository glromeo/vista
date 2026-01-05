#include "sync.h"

void Sync::notify() {
  std::lock_guard<std::mutex> lk(m);
  ready = true;
  cv.notify_one();
}

void Sync::wait() {
  std::unique_lock<std::mutex> lk(m);
  cv.wait(lk, [&] { return ready; });
}

void Sync::reset() {
  std::lock_guard<std::mutex> lk(m);
  ready = false;
}