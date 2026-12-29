// the constants a draw's shaders read, and the D3D11 buffers they are uploaded to. a dynamic buffer keeps nothing
// across a discarding map, so what decides an upload is what the last one wrote.
#pragma once
#include "d3d9_common.hpp"
#include <algorithm>
#include <bit>
#include <vector>

namespace mullion::d3d9 {

// writes the first `used` of the `size` bytes at `data` into `buffer`, which is made `size` bytes long by the first
// call
HRESULT update_constants(
    ID3D11Device *device, ID3D11DeviceContext *context, ComPtr<ID3D11Buffer> &buffer, const void *data, UINT size,
    UINT used
);

// Dynamic ring constant buffer shared across draws via ID3D11DeviceContext1::*SetConstantBuffers1 offsets.
// Uses 4 round-robin 1 MiB slices with D3D11_QUERY_EVENT fencing; on Neptune+DXMT each slice opts into zero-copy
// direct-SHM unified memory (0 Map/Unmap RPCs, 0 host copies/renames), falling back to deferred NO_OVERWRITE sync on
// D3DMetal or other D3D11.1 backends.
class ConstantRing {
public:
  static constexpr UINT kSlices = 4u;
  static constexpr UINT kCapacity = 1024u * 1024u;
  static constexpr UINT kFallbackCapacity = 64u * 1024u;
  static constexpr UINT kDrawReserve = 16u * 1024u;

  bool init_direct_shm(ID3D11Device *device, ID3D11DeviceContext *context);
  bool prepare_draw(ID3D11DeviceContext *context);

  HRESULT allocate(
      ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT used_bytes,
      UINT &out_first, UINT &out_num, uint64_t &out_gen
  );

  void finish_draw(ID3D11DeviceContext *context) {
    if (mapped_) {
      context->Unmap(slices_[active_].buffer.Get(), 0);
      mapped_ = nullptr;
    }
  }

  void discard_device() {
    for (auto &s : slices_) {
      s.buffer.Reset();
      s.fence.Reset();
      s.capacity = 0;
      s.fence_issued = false;
      s.direct_shm = false;
    }
    active_ = 0;
    cursor_ = 0;
    mapped_ = nullptr;
    needs_discard_ = true;
    ++generation_;
  }

  ID3D11Buffer *buffer() const {
    return slices_[active_].buffer.Get();
  }
  uint64_t generation() const {
    return generation_;
  }

private:
  struct Slice {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11Query> fence;
    UINT capacity = 0;
    bool fence_issued = false;
    bool direct_shm = false;
  };
  Slice slices_[kSlices];
  UINT active_ = 0;
  UINT cursor_ = 0;
  uint64_t generation_ = 1;
  bool needs_discard_ = true;
  char *mapped_ = nullptr;
};

// the registers of one type a Set*ShaderConstant* call writes and a stage's program reads
template <typename T, UINT Width> class ConstantTable {
public:
  explicit ConstantTable(UINT registers) : values_(size_t(registers) * Width) {}

  UINT
  registers() const {
    return UINT(values_.size() / Width);
  }

  bool
  holds(UINT start, UINT count) const {
    return count <= registers() && start <= registers() - count;
  }

  // one past the last register that is not zero, at most
  UINT
  written() const {
    return written_;
  }

  const T *
  read(UINT start) const {
    return &values_[size_t(start) * Width];
  }

  // games set the values a register already has: that is no change
  void
  write(UINT start, const T *data, UINT count) {
    T *registers = &values_[size_t(start) * Width];
    const size_t bytes = size_t(count) * Width * sizeof(T);
    if (!memcmp(registers, data, bytes))
      return;
    memcpy(registers, data, bytes);
    ++write_gen_;
    for (auto &b : buckets_)
      b.current = std::min(b.current, start);
    ring_current_ = std::min(ring_current_, start);
    // a state block restores the whole table, most of it registers no one wrote
    const auto zero = [](T value) { return value == T{}; };
    UINT end = start + count;
    while (end > written_ && std::all_of(read(end - 1), read(end - 1) + Width, zero))
      end--;
    written_ = std::max(written_, end);
  }

  void
  reset() {
    std::ranges::fill(values_, T{});
    ++write_gen_;
    for (auto &b : buckets_)
      b.current = 0;
    ring_current_ = 0;
    written_ = 0;
  }

  void
  discard_device() {
    for (auto &b : buckets_) {
      b.buffer.Reset();
      b.capacity = b.current = 0;
    }
    active_ = 0;
    ring_gen_ = 0;
    ring_first_ = ring_num_ = ring_current_ = 0;
    using_ring_ = false;
  }

  // the buffer with its first `registers` registers up to date, which are all the program reads
  HRESULT
  upload(ID3D11Device *device, ID3D11DeviceContext *context, UINT registers) {
    // Power-of-2 buckets (16, 32, 64, 128, 256, >256) keep dynamic constant uploads sized to what the bound shader
    // actually reads instead of always shipping the largest table seen so far over Neptune.
    UINT idx = 0;
    UINT want_cap = 16;
    if (registers > 256) {
      idx = 5;
      want_cap = std::min(this->registers(), std::bit_ceil(registers));
    } else if (registers > 128) {
      idx = 4;
      want_cap = 256;
    } else if (registers > 64) {
      idx = 3;
      want_cap = 128;
    } else if (registers > 32) {
      idx = 2;
      want_cap = 64;
    } else if (registers > 16) {
      idx = 1;
      want_cap = 32;
    }
    want_cap = std::min(this->registers(), want_cap);
    active_ = idx;
    auto &b = buckets_[idx];
    if (registers <= b.current)
      return S_OK;
    constexpr UINT stride = Width * sizeof(T);
    if (!b.buffer || registers > b.capacity) {
      ComPtr<ID3D11Buffer> next;
      HRESULT hr = update_constants(device, context, next, values_.data(), want_cap * stride, want_cap * stride);
      if (FAILED(hr))
        return hr;
      b.buffer = std::move(next);
      b.capacity = b.current = want_cap;
      return S_OK;
    }
    HRESULT hr = update_constants(device, context, b.buffer, values_.data(), b.capacity * stride, registers * stride);
    if (SUCCEEDED(hr))
      b.current = registers;
    return hr;
  }

  ID3D11Buffer *
  buffer() const {
    return buckets_[active_].buffer.Get();
  }

  HRESULT
  upload_ring(ID3D11Device *device, ID3D11DeviceContext *context, ConstantRing *ring, UINT registers) {
    if (!ring || registers > 256u) {
      using_ring_ = false;
      return upload(device, context, registers);
    }
    using_ring_ = true;
    if (ring_gen_ == ring->generation() && registers <= ring_current_)
      return S_OK;
    constexpr UINT stride = Width * sizeof(T);
    HRESULT hr = ring->allocate(device, context, values_.data(), registers * stride, ring_first_, ring_num_, ring_gen_);
    if (SUCCEEDED(hr))
      ring_current_ = registers;
    return hr;
  }

  ID3D11Buffer *
  bound_buffer(const ConstantRing *ring) const {
    return (using_ring_ && ring) ? ring->buffer() : buckets_[active_].buffer.Get();
  }
  UINT
  first_constant() const {
    return using_ring_ ? ring_first_ : 0u;
  }
  UINT
  num_constants() const {
    return using_ring_ ? ring_num_ : 0u;
  }
  uint64_t
  write_gen() const {
    return write_gen_;
  }

private:
  struct Bucket {
    ComPtr<ID3D11Buffer> buffer;
    UINT capacity = 0;
    UINT current = 0;
  };
  std::vector<T> values_;
  Bucket buckets_[6];
  UINT active_ = 0;
  UINT written_ = 0;
  uint64_t write_gen_ = 1;
  uint64_t ring_gen_ = 0;
  UINT ring_first_ = 0;
  UINT ring_num_ = 0;
  UINT ring_current_ = 0;
  bool using_ring_ = false;
};

inline constexpr UINT kFloatConstants = 256, kIntConstants = 16, kBoolConstants = 16;

// and those of a vertex shader under software vertex processing (Microsoft Learn, "vs_2_sw")
inline constexpr UINT kSoftwareFloatConstants = 8192, kSoftwareIntConstants = 2048, kSoftwareBoolConstants = 2048;

struct ShaderConstants {
  explicit ShaderConstants(bool software = false)
      : floats(software ? kSoftwareFloatConstants : kFloatConstants),
        ints(software ? kSoftwareIntConstants : kIntConstants),
        bools(software ? kSoftwareBoolConstants : kBoolConstants) {}

  ConstantTable<float, 4> floats;
  ConstantTable<int32_t, 4> ints;
  ConstantTable<WINBOOL, 1> bools;

  void
  reset() {
    floats.reset();
    ints.reset();
    bools.reset();
  }

  void
  discard_device() {
    floats.discard_device();
    ints.discard_device();
    bools.discard_device();
  }
};

// a block the draw path works out whole for each draw, uploaded when its bytes differ from the last draw's
class ConstantBlock {
public:
  HRESULT update(ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT size);
  HRESULT update_ring(
      ID3D11Device *device, ID3D11DeviceContext *context, ConstantRing *ring, const void *data, UINT size
  );

  ID3D11Buffer *
  buffer() const {
    return buffer_.Get();
  }
  ID3D11Buffer *
  bound_buffer(const ConstantRing *ring) const {
    return (using_ring_ && ring) ? ring->buffer() : buffer_.Get();
  }
  UINT
  first_constant() const {
    return using_ring_ ? ring_first_ : 0u;
  }
  UINT
  num_constants() const {
    return using_ring_ ? ring_num_ : 0u;
  }
  uint64_t
  write_gen() const {
    return write_gen_;
  }

private:
  ComPtr<ID3D11Buffer> buffer_;
  std::vector<char> contents_;
  uint64_t write_gen_ = 1;
  uint64_t ring_gen_ = 0;
  UINT ring_first_ = 0;
  UINT ring_num_ = 0;
  bool using_ring_ = false;
};

} // namespace mullion::d3d9
