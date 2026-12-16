#pragma once

#include "Metal.hpp"
#include "dxmt_gw2_residency.hpp"
#include "log/log.hpp"
#include "thread.hpp"
#include "util_math.hpp"
#include <mutex>
#include <queue>

namespace dxmt {

constexpr size_t kStagingBlockSize = 0x2000000; // 32MB
constexpr size_t kStagingBlockSizeForDeferredContext = 0x200000; // 2MB
constexpr size_t kStagingBlockLifetime = 300;

template <typename Allocator, size_t BlockSize = kStagingBlockSize, class mutex = dxmt::mutex> class RingBumpState {

public:

  static constexpr size_t block_size = BlockSize;

  RingBumpState(Allocator &&allocator) : allocator_(std::move(allocator)) {}

  std::pair<typename Allocator::Block &, uint64_t>
  allocate(uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment);

  void free_blocks(uint64_t coherent_id);

private:
  struct Allocation {
    size_t allocated_size;
    size_t total_size;
    uint64_t last_used_seq_id;
    uint64_t inc_time_to_live;
    Allocator::Block block;
  };

  Allocation &allocate_or_reuse_block(uint64_t seq_id, uint64_t coherent_id, size_t block_size);

  std::pair<typename Allocator::Block &, uint64_t>
  suballocate(Allocation &allocation, size_t size, size_t alignment) {
    auto offset = align(allocation.allocated_size, alignment);
    allocation.allocated_size = offset + size;
    return {allocation.block, offset};
  };

  std::queue<Allocation> fifo;
  mutex mutex_;
  Allocator allocator_;
};

class GpuPrivateBufferBlockAllocator {
public:
  // gw2 (#418): gw2_resident: on Metal 4 (gw2::mtl4DeviceResidency), each block enters the device's
  // residency set when it is made and leaves it when it is freed
  GpuPrivateBufferBlockAllocator(WMT::Device device, WMTResourceOptions block_options, bool gw2_resident = false) {
    device_ = device;
    buffer_info_.memory.set(nullptr);
    buffer_info_.options = block_options;
    gw2_resident_ = gw2_resident;
  }

  class Block {
  public:
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t gpu_address;
    uint64_t gw2_resident_bytes = 0; // gw2 (#418)

    Block() = default;
    Block(const Block &copy) = delete;
    Block(Block &&move) noexcept {
      buffer = std::move(move.buffer);
      gpu_address = move.gpu_address;
      gw2_resident_bytes = move.gw2_resident_bytes;
      move.gw2_resident_bytes = 0;
    }
    ~Block() {
      if (gw2_resident_bytes) { // gw2 (#418)
        obj_handle_t handle = buffer.handle;
        gw2::residencyRemove(&handle, 1, gw2_resident_bytes);
      }
      if (buffer.handle) // gw2 (#375): the residency audit sees the block go
        gw2::residencyAuditFreed(&buffer.handle, 1);
    }
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    buffer_info_.length = block_size;
    block.buffer = device_.newBuffer(buffer_info_);
    block.gpu_address = buffer_info_.gpu_address;
    obj_handle_t handle = block.buffer.handle;
    if (gw2_resident_ && handle && gw2::mtl4DeviceResidency() && gw2::residencyAdd(device_, &handle, 1, block_size))
      block.gw2_resident_bytes = block_size; // gw2 (#418)
    return block;
  };

private:
  WMT::Device device_;
  WMTBufferInfo buffer_info_;
  bool gw2_resident_; // gw2 (#418)
};

class StagingBufferBlockAllocator {
public:
  // gw2 (#153): gw2_resident: on Metal 4 (gw2::mtl4DeviceResidency), each block enters the device's
  // residency set when it is made and leaves it when it is freed (the argument-buffer ring)
  StagingBufferBlockAllocator(
      WMT::Device device, WMTResourceOptions block_options, bool placed_buffer = true, bool gw2_resident = false
  ) {
    device_ = device;
    buffer_info_ = block_options;
    placed_buffer_ = placed_buffer;
    gw2_resident_ = gw2_resident;
  }

  class Block {
  public:
    WMT::Reference<WMT::Buffer> buffer;
    uint64_t gpu_address;
    void *mapped_address;
    // gw2 (#153): the block's bytes while it is in the device's residency set, else 0. A ring frees a
    // block only after the last chunk that used it retired.
    uint64_t gw2_resident_bytes = 0;

    ~Block() {
      if (gw2_resident_bytes) {
        obj_handle_t handle = buffer.handle;
        gw2::residencyRemove(&handle, 1, gw2_resident_bytes);
      }
      if (buffer.handle) // gw2 (#375): the residency audit sees the block go
        gw2::residencyAuditFreed(&buffer.handle, 1);
      if (mapped_address) {
        free(mapped_address);
        mapped_address = nullptr;
      }
    };

    Block() = default;

    Block(const Block &) = delete;
    Block(Block &&move) {
      buffer = std::move(move.buffer);
      gpu_address = move.gpu_address;
      mapped_address = move.mapped_address;
      move.mapped_address = nullptr;
      gw2_resident_bytes = move.gw2_resident_bytes;
      move.gw2_resident_bytes = 0;
    };
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    block.mapped_address = placed_buffer_ ? malloc(block_size) : nullptr;
    WMTBufferInfo info;
    info.options = buffer_info_;
    info.memory.set(block.mapped_address);
    info.length = block_size;
    block.buffer = device_.newBuffer(info);
    block.gpu_address = info.gpu_address;
    obj_handle_t handle = block.buffer.handle;
    if (gw2_resident_ && handle && gw2::mtl4DeviceResidency() && gw2::residencyAdd(device_, &handle, 1, block_size))
      block.gw2_resident_bytes = block_size;
    return block;
  };

private:
  WMT::Device device_;
  WMTResourceOptions buffer_info_;
  bool placed_buffer_;
  bool gw2_resident_;
};

class HostBufferBlockAllocator {
public:
  class Block {
  public:
    void *ptr;

    Block() = default;

    Block(const Block &) = delete;
    Block(Block &&move) {
      ptr = move.ptr;
      move.ptr = nullptr;
    };

    ~Block() {
      if (ptr) {
        free(ptr);
        ptr = nullptr;
      }
    };
  };

  Block
  allocate(size_t block_size) {
    Block block{};
    block.ptr = malloc(block_size);
    return block;
  };
};

template <typename Allocator, size_t BlockSize, class mutex>
std::pair<typename Allocator::Block &, uint64_t>
RingBumpState<Allocator, BlockSize, mutex>::allocate(
    uint64_t seq_id, uint64_t coherent_id, size_t size, size_t alignment
) {
  std::lock_guard<mutex> lock(mutex_);
  while (!fifo.empty()) {
    auto &latest = fifo.back();
    if ((align(latest.allocated_size, alignment) + size) > latest.total_size) {
      break;
    }
    latest.last_used_seq_id = seq_id;
    return suballocate(latest, size, alignment);
  }
  return suballocate(
      allocate_or_reuse_block(
          seq_id, coherent_id, std::max(size, BlockSize) // in case required size is larger than block size
      ),
      size, alignment
  );
};

template <typename Allocator, size_t BlockSize, class mutex>
void
RingBumpState<Allocator, BlockSize, mutex>::free_blocks(uint64_t coherent_id) {
  std::lock_guard<mutex> lock(mutex_);
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id > coherent_id)
      break;
    auto expired = (coherent_id - front.last_used_seq_id) > kStagingBlockLifetime ||
                   front.inc_time_to_live > kStagingBlockLifetime || coherent_id == -1ull;
    auto adhoc = front.total_size != BlockSize;
    if (expired || adhoc) {
      // can be deallocated
      fifo.pop();
      continue;
    }
    front.inc_time_to_live++;
    break;
  }
};

template <typename Allocator, size_t BlockSize, class mutex>
RingBumpState<Allocator, BlockSize, mutex>::Allocation &
RingBumpState<Allocator, BlockSize, mutex>::allocate_or_reuse_block(
    uint64_t seq_id, uint64_t coherent_id, size_t block_size
) {
  while (!fifo.empty()) {
    auto &front = fifo.front();
    if (front.last_used_seq_id < coherent_id) {
      if (front.total_size != BlockSize) {
        fifo.pop();
        continue;
      } else if (front.total_size >= block_size) {
        gw2::residencyAuditRingReused(front.block); // gw2 (#375)
        front.last_used_seq_id = seq_id;
        front.allocated_size = 0;
        front.inc_time_to_live = 0;
        fifo.push(std::move(front));
        fifo.pop();
        return fifo.back();
      }
      WARN("forced to allocate new block of size ", block_size);
    }
    break;
  }
  fifo.push({
      .allocated_size = 0,
      .total_size = block_size,
      .last_used_seq_id = seq_id,
      .inc_time_to_live = 0,
      .block = allocator_.allocate(block_size),
  });
  return fifo.back();
};

} // namespace dxmt