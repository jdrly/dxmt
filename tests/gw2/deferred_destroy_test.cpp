// gw2-test: pure
// gw2-build: clang++ -std=c++20 -O1 -Wall -Wextra -Itests/gw2/shim -Isrc/util -Isrc/d3d11 tests/gw2/deferred_destroy_test.cpp -o $OUT
//
// gw2 (#424): the deferred destruction of released resources (src/d3d11/d3d11_gw2_deferred.hpp), with
// the real ComObject (src/util/com/com_object.hpp) and Com. The resource here has TResourceBase's
// ReleasePrivate, which no native test can build.
//
// - The last Release() keeps the resource whole until destroy() (the immediate context's commit), which
//   destroys it once. A resource something still holds isn't kept, and goes at the commit after its
//   last holder lets go.
// - A resource taken up again after its last Release() (invalid, but D3D11 games do it) survives the
//   commit and is destroyed at its next last reference, not kept twice.
// - A destructor that releases another resource during a commit: that one goes at the next commit.
// - close() destroys what was kept, and from then on a resource goes at its last reference, also when
//   the device's reference to the list is gone. Without a list (DXMT_DEFERRED_DESTROY=0) too.
// - Threads that release while another one commits: every resource is destroyed exactly once.
// - Every list goes with its last reference: nothing allocated here is left at the end.

#include <cstdint>
typedef unsigned long ULONG;
#define STDMETHODCALLTYPE

#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "d3d11_gw2_deferred.hpp"
#include <cstdio>
#include <cstdlib>
#include <new>
#include <thread>

using namespace dxmt;

static int failures = 0;
#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
      failures++;                                                                                  \
    }                                                                                              \
  } while (0)

static std::atomic<long> blocks{0};
void *
operator new(std::size_t size) {
  blocks++;
  if (void *p = std::malloc(size))
    return p;
  throw std::bad_alloc();
}
void
operator delete(void *p) noexcept {
  if (p)
    blocks--;
  std::free(p);
}
void
operator delete(void *p, std::size_t) noexcept {
  operator delete(p);
}

struct Common { // D3D11ResourceCommon's part
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  virtual void AddRefPrivate() = 0;
  virtual void ReleasePrivate() = 0;
};
using List = gw2::DeferredDestruction<Common>;

static std::atomic<int> alive{0}, destroyed{0};

struct Resource final : ComObject<Common> {
  explicit Resource(const Rc<List> &list, Common *child = nullptr) : deferred(list), child(child) {
    alive++;
  }
  ~Resource() {
    alive--;
    destroyed++;
    if (child)
      child->Release();
  }
  void
  ReleasePrivate() final {
    if (likely(--this->m_refPrivate))
      return;
    if (deferred.keep(this, this->m_refPrivate))
      return;
    this->m_refPrivate += 0x80000000;
    delete this;
  }

  gw2::DeferredRelease<Common> deferred;
  Common *child;
};

static void
commits() {
  Rc<List> list = new List();
  destroyed = 0;
  auto *a = ref(new Resource(list));
  a->Release();
  CHECK(alive == 1);
  list->destroy();
  CHECK(alive == 0 && destroyed == 1);
  list->destroy();
  CHECK(destroyed == 1);

  // bound (a private reference): not kept until it is unbound
  auto *b = ref(new Resource(list));
  {
    Com<Resource, false> bound = b;
    b->Release();
    list->destroy();
    CHECK(alive == 1);
  }
  CHECK(alive == 1);
  list->destroy();
  CHECK(alive == 0 && destroyed == 2);
}

static void
takenUpAgain() {
  Rc<List> list = new List();
  auto *a = ref(new Resource(list));
  a->Release();
  a->AddRef();
  list->destroy();
  CHECK(alive == 1);
  a->Release();
  CHECK(alive == 0);
  list->destroy();
  CHECK(alive == 0);
}

static void
nested() {
  Rc<List> list = new List();
  auto *child = ref(new Resource(list));
  ref(new Resource(list, child))->Release();
  list->destroy();
  CHECK(alive == 1);
  list->destroy();
  CHECK(alive == 0);
}

static void
closed() {
  Rc<List> list = new List();
  auto *child = ref(new Resource(list));
  auto *kept = ref(new Resource(list, child));
  auto *later = ref(new Resource(list));
  kept->Release();
  list->close();
  CHECK(alive == 1);
  list = nullptr; // the device is gone; `later` holds the list
  later->Release();
  CHECK(alive == 0);

  ref(new Resource(nullptr))->Release(); // DXMT_DEFERRED_DESTROY=0
  CHECK(alive == 0);
}

static void
threads() {
  constexpr int kThreads = 3, kEach = 20000;
  destroyed = 0;
  Rc<List> list = new List();
  std::atomic<int> running{kThreads};
  std::vector<std::thread> releasing;
  for (int t = 0; t < kThreads; t++)
    releasing.emplace_back([&] {
      for (int i = 0; i < kEach; i++)
        ref(new Resource(list))->Release();
      running--;
    });
  while (running.load())
    list->destroy();
  for (auto &thread : releasing)
    thread.join();
  list->destroy();
  CHECK(alive == 0);
  CHECK(destroyed == kThreads * kEach);

  // the device closes its list and goes while another thread still releases
  for (int round = 0; round < 500; round++) {
    Rc<List> device = new List();
    std::vector<Resource *> resources;
    for (int i = 0; i < 16; i++)
      resources.push_back(ref(new Resource(device)));
    std::thread other([&] {
      for (auto *resource : resources)
        resource->Release();
    });
    device->close();
    device = nullptr;
    other.join();
  }
  CHECK(alive == 0);
}

int
main() {
  long before = blocks;
  commits();
  takenUpAgain();
  nested();
  closed();
  threads();
  CHECK(blocks == before);
  if (failures) {
    std::printf("deferred_destroy_test: %d failures\n", failures);
    return 1;
  }
  std::printf("deferred_destroy_test: ok\n");
  return 0;
}
