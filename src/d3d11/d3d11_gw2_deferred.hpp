#pragma once

// gw2 (#424): port of athei bbf9ddf. Direct3D 11 defers the destruction of objects, and a Flush destroys
// what was deferred (ID3D11DeviceContext::Flush). DXMT destroyed a buffer or texture at its last
// reference, so a call on it after the game's last Release() went through freed memory.
//
// The reference that would destroy a resource now gives it to the device's list, once and with one
// private reference. The immediate context empties the list right after each commit, when the chunk holds
// what it uses, and in a Flush that has nothing to commit. Only a resource nothing holds gets here: one
// that is bound or has a view still has a private reference.
//
// - Only the D3D11 object lives longer. Its Buffer or Texture, their allocations, staging copies and
//   residency are counted by the chunks that use them, as before, so nothing here decides when Metal may
//   lose an object (ADR 0003). The objects go on the thread that commits, not on the one that released.
// - A resource holds the list, not the device, because it may be released after it. The device closes
//   the list before its own teardown; from then on a resource goes at its last reference.
// - DXMT_DEFERRED_DESTROY=0: the device has no list, and every resource goes at its last reference.
//
// Pure C++ (no Windows, no Metal): tests/gw2/deferred_destroy_test.cpp runs it with the real ComObject.

#include "rc/util_rc_ptr.hpp"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace dxmt {
struct D3D11ResourceCommon;
}

namespace dxmt::gw2 {

template <typename Resource> class DeferredDestruction {
public:
  // Rc only counts: the object goes with its last reference here, as DXMT's others do (athei's list
  // derives from RcObject, which never deletes, so it leaked with each device)
  void
  incRef() {
    refs_.fetch_add(1, std::memory_order_acquire);
  }
  void
  decRef() {
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1)
      delete this;
  }

  // Takes the resource's one private reference; false once closed.
  bool
  keep(Resource *resource) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    if (closed_)
      return false;
    kept_.push_back(resource);
    pending_.store(true, std::memory_order_release);
    return true;
  }

  // Destroys what was kept. Each commit calls it: one load when there is nothing.
  void
  destroy() {
    if (pending_.load(std::memory_order_acquire))
      release(false);
  }

  // The device goes, or is lost for good: destroys what was kept, and keeps nothing more.
  void
  close() {
    release(true);
  }

private:
  void
  release(bool close) {
    std::vector<Resource *> kept;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);
      closed_ |= close;
      pending_.store(false, std::memory_order_relaxed);
      kept.swap(kept_);
    }
    // outside the lock: a destructor can release another resource, or the game's private data
    for (auto resource : kept)
      resource->ReleasePrivate();
  }

  std::atomic<uint32_t> refs_ = 0;
  dxmt::mutex mutex_;
  std::vector<Resource *> kept_; // mutex_
  bool closed_ = false;          // mutex_
  std::atomic<bool> pending_ = false;
};

// A resource's side of it.
template <typename Resource> class DeferredRelease {
public:
  explicit DeferredRelease(const Rc<DeferredDestruction<Resource>> &list) : list_(list) {}

  // `refs`, the resource's private count, just reached 0. False: the caller destroys the resource. True:
  // the list has it, and another thread may have destroyed it already, so the caller touches nothing.
  bool
  keep(Resource *resource, std::atomic<uint32_t> &refs) {
    if (!list_ || kept_)
      return false;
    kept_ = true;
    refs = 1;
    // a reference of its own: the resource and the device can both go before the list's keep() returns
    auto list = list_;
    if (list->keep(resource))
      return true;
    refs = 0;
    return false;
  }

private:
  Rc<DeferredDestruction<Resource>> list_;
  bool kept_ = false;
};

using DeferredResources = DeferredDestruction<D3D11ResourceCommon>;

// A new device's list; null with DXMT_DEFERRED_DESTROY=0. In d3d11_device.cpp, with the switch.
Rc<DeferredResources> makeDeferredResources();

} // namespace dxmt::gw2
