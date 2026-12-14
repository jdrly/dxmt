// gw2-test: pure
// gw2-build: clang++ -std=c++20 -O1 -pthread -Itests/gw2/shim tests/gw2/thread_fn_test.cpp -o $OUT

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#define WINAPI
using DWORD = uint32_t;
using HANDLE = std::thread *;
struct SYSTEM_INFO {
  DWORD dwNumberOfProcessors;
};
constexpr int STACK_SIZE_PARAM_IS_A_RESERVATION = 0, INFINITE = -1, FALSE = 0, WAIT_FAILED = -1;
constexpr int THREAD_PRIORITY_NORMAL = 0, THREAD_PRIORITY_LOWEST = -2;
void GetSystemInfo(SYSTEM_INFO *) {}
void SetThreadPriority(HANDLE, int) {}

enum class Exit { BeforeCreateReturns, DuringWait, AfterOwner, StartFailed };
static Exit order;
static std::thread worker;
static std::atomic<bool> release;
static int closes, waits;

HANDLE
CreateThread(void *, size_t, DWORD (*proc)(void *), void *arg, int, void *) {
  if (order == Exit::StartFailed)
    return nullptr;
  worker = std::thread(proc, arg);
  if (order == Exit::BeforeCreateReturns)
    worker.join();
  return &worker;
}

int
WaitForSingleObjectEx(HANDLE handle, int, int) {
  assert(handle == &worker);
  ++waits;
  if (order == Exit::DuringWait) {
    release.store(true);
    release.notify_one();
    worker.join();
  }
  return 0;
}

void
CloseHandle(HANDLE handle) {
  assert(handle == &worker);
  ++closes;
}

#define DXMT_GW2_THREAD_TEST
#include "../../src/util/thread.hpp"

void dxmt::pinModuleForThreads() {}

struct Probe {
  std::atomic<int> &destroyed;
  ~Probe() { ++destroyed; }
};

void
check(Exit exit, bool join) {
  order = exit;
  waits = closes = 0;
  release = exit == Exit::BeforeCreateReturns;
  std::atomic<int> destroyed = 0;
  {
    dxmt::thread owner([probe = std::make_shared<Probe>(destroyed)] { release.wait(false); });
    assert(owner.joinable() && destroyed == 0);
    if (join)
      owner.join();
    else
      owner.detach();
    assert(!owner.joinable() && closes == 1 && waits == int(join));
    assert(destroyed == 0);
  }
  if (exit == Exit::AfterOwner) {
    assert(destroyed == 0);
    release.store(true);
    release.notify_one();
    worker.join();
  }
  assert(destroyed == 1);
}

int
main() {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    order = Exit::BeforeCreateReturns;
    {
      dxmt::thread dropped([] {});
      std::set_terminate([] { _exit(42); });
    }
    _exit(1);
  }
  int status;
  pid_t reaped = waitpid(child, &status, 0);
  assert(reaped == child && WIFEXITED(status) && WEXITSTATUS(status) == 42);

  order = Exit::StartFailed;
  std::atomic<int> destroyed = 0;
  try {
    dxmt::thread failed([probe = std::make_shared<Probe>(destroyed)] {});
    assert(false);
  } catch (const dxmt::MTLD3DError &) {
    assert(destroyed == 1 && closes == 0);
  }

  check(Exit::BeforeCreateReturns, true);
  check(Exit::DuringWait, true);
  check(Exit::BeforeCreateReturns, false);
  check(Exit::AfterOwner, false);
}
