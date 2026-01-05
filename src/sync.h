#pragma once
#include <mutex>
#include <condition_variable>

class Sync {
private:
  std::mutex m;
  std::condition_variable cv;
  bool ready = false;

public:
  void notify();
  void wait();
  void reset();
};