#include "d3d9_constants.hpp"

namespace mullion::d3d9 {

HRESULT
update_constants(
    ID3D11Device *device, ID3D11DeviceContext *context, ComPtr<ID3D11Buffer> &buffer, const void *data, UINT size,
    UINT used
) {
  if (!buffer) {
    const D3D11_BUFFER_DESC desc{size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    const D3D11_SUBRESOURCE_DATA initial{data, 0, 0};
    return device->CreateBuffer(&desc, &initial, &buffer);
  }
  D3D11_MAPPED_SUBRESOURCE mapped;
  if (HRESULT hr = context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped); FAILED(hr))
    return hr;
  memcpy(mapped.pData, data, used);
  context->Unmap(buffer.Get(), 0);
  return S_OK;
}

namespace {

// Opt-in GUID recognized by Neptune's ID3D11Buffer::SetPrivateData override to back a GPU-fenced dynamic ring buffer
// with zero-copy unified-memory SHM on DXMT. Ignored harmlessly on D3DMetal and native Windows D3D11.
const GUID kDirectShmRingGuid = {
    0x8a5c3b1e, 0x4d2f, 0x4e91, {0xb7, 0xa0, 0x3c, 0x9f, 0x1d, 0x2e, 0x5b, 0x84}
};

struct DirectShmRingReq {
  ID3D11DeviceContext *ctx;
  uint32_t *out_ok;
};

} // namespace

bool
ConstantRing::init_direct_shm(ID3D11Device *device, ID3D11DeviceContext *context) {
  auto &s = slices_[0];
  if (s.buffer)
    return s.direct_shm;
  D3D11_BUFFER_DESC desc{kCapacity, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (FAILED(device->CreateBuffer(&desc, nullptr, &s.buffer))) {
    desc.ByteWidth = kFallbackCapacity;
    if (FAILED(device->CreateBuffer(&desc, nullptr, &s.buffer)))
      return false;
  }
  s.capacity = desc.ByteWidth;
  s.fence_issued = false;
  s.direct_shm = false;
  D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
  if (SUCCEEDED(device->CreateQuery(&qd, &s.fence))) {
    uint32_t ok = 0;
    DirectShmRingReq req{context, &ok};
    s.buffer->SetPrivateData(kDirectShmRingGuid, sizeof(req), &req);
    s.direct_shm = (ok != 0);
  }
  if (!s.direct_shm) {
    s.buffer.Reset();
    s.fence.Reset();
    s.capacity = 0;
    return false;
  }
  active_ = 0;
  cursor_ = 0;
  needs_discard_ = false;
  ++generation_;
  return true;
}

bool
ConstantRing::prepare_draw(ID3D11DeviceContext *context) {
  auto &s = slices_[active_];
  if (!s.buffer || cursor_ + kDrawReserve <= s.capacity)
    return false;
  if (s.direct_shm) {
    if (s.fence) {
      context->End(s.fence.Get());
      s.fence_issued = true;
    }
    active_ = (active_ + 1u) % kSlices;
    auto &next = slices_[active_];
    if (next.direct_shm && next.fence_issued && next.fence) {
      BOOL done = FALSE;
      while (context->GetData(next.fence.Get(), &done, sizeof(done), 0) == S_FALSE)
        SwitchToThread();
      next.fence_issued = false;
    }
    needs_discard_ = !next.direct_shm;
  } else {
    needs_discard_ = true;
  }
  cursor_ = 0;
  ++generation_;
  return true;
}

HRESULT
ConstantRing::allocate(
    ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT used_bytes,
    UINT &out_first, UINT &out_num, uint64_t &out_gen
) {
  const UINT aligned = std::max<UINT>(256u, (used_bytes + 255u) & ~255u);
  auto &s = slices_[active_];
  if (!s.buffer) {
    D3D11_BUFFER_DESC desc{kCapacity, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    HRESULT hr = device->CreateBuffer(&desc, nullptr, &s.buffer);
    if (FAILED(hr)) {
      desc.ByteWidth = kFallbackCapacity;
      hr = device->CreateBuffer(&desc, nullptr, &s.buffer);
      if (FAILED(hr))
        return hr;
    }
    s.capacity = desc.ByteWidth;
    s.fence_issued = false;
    s.direct_shm = false;
    D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    if (SUCCEEDED(device->CreateQuery(&qd, &s.fence))) {
      uint32_t ok = 0;
      DirectShmRingReq req{context, &ok};
      s.buffer->SetPrivateData(kDirectShmRingGuid, sizeof(req), &req);
      s.direct_shm = (ok != 0);
    }
    cursor_ = 0;
    needs_discard_ = !s.direct_shm;
    ++generation_;
  }
  if (aligned > s.capacity)
    return E_INVALIDARG;
  if (cursor_ + aligned > s.capacity) {
    if (mapped_) {
      context->Unmap(s.buffer.Get(), 0);
      mapped_ = nullptr;
    }
    prepare_draw(context);
    return allocate(device, context, data, used_bytes, out_first, out_num, out_gen);
  }
  if (!mapped_) {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const D3D11_MAP mode = (!s.direct_shm && needs_discard_) ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE;
    if (HRESULT hr = context->Map(s.buffer.Get(), 0, mode, 0, &mapped); FAILED(hr))
      return hr;
    mapped_ = static_cast<char *>(mapped.pData);
    needs_discard_ = false;
  }
  const UINT off = cursor_;
  if (used_bytes)
    memcpy(mapped_ + off, data, used_bytes);
  cursor_ = off + aligned;
  out_first = off >> 4;
  out_num = aligned >> 4;
  out_gen = generation_;
  return S_OK;
}

HRESULT
ConstantBlock::update(ID3D11Device *device, ID3D11DeviceContext *context, const void *data, UINT size) {
  using_ring_ = false;
  if (contents_.size() == size && !memcmp(contents_.data(), data, size))
    return S_OK;
  if (HRESULT hr = update_constants(device, context, buffer_, data, size, size); FAILED(hr))
    return hr;
  const char *bytes = static_cast<const char *>(data);
  contents_.assign(bytes, bytes + size);
  return S_OK;
}

HRESULT
ConstantBlock::update_ring(
    ID3D11Device *device, ID3D11DeviceContext *context, ConstantRing *ring, const void *data, UINT size
) {
  if (!ring)
    return update(device, context, data, size);
  using_ring_ = true;
  if (ring_gen_ == ring->generation() && contents_.size() == size && !memcmp(contents_.data(), data, size))
    return S_OK;
  HRESULT hr = ring->allocate(device, context, data, size, ring_first_, ring_num_, ring_gen_);
  if (FAILED(hr))
    return hr;
  const char *bytes = static_cast<const char *>(data);
  contents_.assign(bytes, bytes + size);
  return S_OK;
}

} // namespace mullion::d3d9
