// Standalone Direct3D 10 / 10.1 Core layered over public ID3D11Device / ID3D11DeviceContext.
// Adapted from Mullion / DXMT src/d3d10 (LGPL-2.1+).
#include "d3d10core_wrapper.hpp"

#include <cstdio>
#include <span>

namespace obelisk::d3d10 {

namespace {

std::mutex g_dev_mtx;
std::unordered_map<void *, D3D10Device *> g_devices;

template <typename Wrapper, typename D3D10Iface>
inline auto unwrap_d3d11(D3D10Iface *ptr) {
  return ptr ? static_cast<Wrapper *>(ptr)->d3d11.Get() : nullptr;
}

inline ComPtr<ID3D11Resource> unwrap_resource(ID3D10Resource *res) {
  ComPtr<ID3D11Resource> out;
  if (res) res->QueryInterface(IID_PPV_ARGS(&out));
  return out;
}

template <typename T>
inline void init_return_ptr(T **out) {
  if (out) *out = nullptr;
}

// Before Direct3D 10.1 a depth stencil resource is not a valid copy destination.
static bool copies_into(D3D10_FEATURE_LEVEL1 level, ID3D11Resource *res) {
  if (!res || level >= D3D10_FEATURE_LEVEL_10_1) return true;
  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  res->GetType(&dim);
  UINT bind = 0;
  if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    D3D11_TEXTURE1D_DESC desc{};
    static_cast<ID3D11Texture1D *>(res)->GetDesc(&desc);
    bind = desc.BindFlags;
  } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    D3D11_TEXTURE2D_DESC desc{};
    static_cast<ID3D11Texture2D *>(res)->GetDesc(&desc);
    bind = desc.BindFlags;
  }
  return !(bind & D3D11_BIND_DEPTH_STENCIL);
}

template <typename Wrapper, UINT Slots, typename D3D11, typename D3D10, typename Set>
void set_to_d3d11(UINT start, UINT count, D3D10 *const *in, Set set) {
  if (count > Slots) return;
  D3D11 *objects[Slots];
  for (UINT i = 0; i < count; i++)
    objects[i] = in ? unwrap_d3d11<Wrapper>(in[i]) : nullptr;
  set(start, count, objects);
}

template <typename Wrapper, UINT Slots, typename D3D11, typename D3D10, typename Get, typename... WrapArgs>
void get_from_d3d11(D3D10Device *dev, UINT start, UINT count, D3D10 **out, Get get, WrapArgs &&...args) {
  if (!out) return;
  D3D11 *objects[Slots]{};
  const UINT there = start < Slots ? std::min(count, Slots - start) : 0;
  if (there) get(start, there, objects);
  for (UINT i = 0; i < count; i++) {
    out[i] = nullptr;
    if (i < there && objects[i]) {
      dev->wrap_object<Wrapper>(objects[i], &out[i], std::forward<WrapArgs>(args)...);
      objects[i]->Release();
    }
  }
}

} // namespace

D3D10Device::D3D10Device(
    ComPtr<ID3D11Device> dev, ComPtr<ID3D11DeviceContext> ctx, D3D_FEATURE_LEVEL fl, bool mt_protected
)
    : dev_(std::move(dev)), ctx_(std::move(ctx)), fl_(fl), mt_protected_(mt_protected) {
  InitializeCriticalSection(&mt_cs_);
  ComPtr<IUnknown> unk;
  dev_->QueryInterface(IID_PPV_ARGS(&unk));
  dev_key_ = unk.Get();
  std::lock_guard<std::mutex> lk(g_dev_mtx);
  g_devices[dev_key_] = this;
}

D3D10Device::~D3D10Device() {
  {
    std::lock_guard<std::mutex> lk(g_dev_mtx);
    auto it = g_devices.find(dev_key_);
    if (it != g_devices.end() && it->second == this)
      g_devices.erase(it);
  }
  ctx_.Reset();
  dev_.Reset();
  DeleteCriticalSection(&mt_cs_);
}

ComPtr<D3D10Device> D3D10Device::find_for(ID3D11Device *d11) {
  if (!d11) return nullptr;
  ComPtr<IUnknown> unk;
  d11->QueryInterface(IID_PPV_ARGS(&unk));
  void *key = unk.Get();
  std::lock_guard<std::mutex> lk(g_dev_mtx);
  auto it = g_devices.find(key);
  if (it != g_devices.end() && it->second->try_add_ref()) {
    ComPtr<D3D10Device> res;
    res.Attach(it->second);
    return res;
  }
  return nullptr;
}

void D3D10Device::register_wrapper(void *key, WrapperBase *w) {
  std::lock_guard<std::mutex> lk(map_mtx_);
  wrappers_[key] = w;
}

void D3D10Device::unregister_wrapper(void *key, WrapperBase *w) {
  std::lock_guard<std::mutex> lk(map_mtx_);
  auto it = wrappers_.find(key);
  if (it != wrappers_.end() && it->second == w)
    wrappers_.erase(it);
}

HRESULT D3D10Device::wrap_resource(ID3D11Resource *res, REFIID riid, void **out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (!res) return E_INVALIDARG;

  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  res->GetType(&dim);

  switch (dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
      ComPtr<ID3D11Buffer> buf;
      HRESULT hr = res->QueryInterface(IID_PPV_ARGS(&buf));
      if (FAILED(hr)) return hr;
      ComPtr<ID3D10Buffer> w;
      hr = wrap_object<D3D10Buffer>(buf.Get(), w.GetAddressOf(), ctx_.Get());
      return SUCCEEDED(hr) ? w->QueryInterface(riid, out) : hr;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      ComPtr<ID3D11Texture1D> tex;
      HRESULT hr = res->QueryInterface(IID_PPV_ARGS(&tex));
      if (FAILED(hr)) return hr;
      ComPtr<ID3D10Texture1D> w;
      hr = wrap_object<D3D10Texture1D>(tex.Get(), w.GetAddressOf(), ctx_.Get());
      return SUCCEEDED(hr) ? w->QueryInterface(riid, out) : hr;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      ComPtr<ID3D11Texture2D> tex;
      HRESULT hr = res->QueryInterface(IID_PPV_ARGS(&tex));
      if (FAILED(hr)) return hr;
      ComPtr<ID3D10Texture2D> w;
      hr = wrap_object<D3D10Texture2D>(tex.Get(), w.GetAddressOf(), ctx_.Get());
      return SUCCEEDED(hr) ? w->QueryInterface(riid, out) : hr;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      ComPtr<ID3D11Texture3D> tex;
      HRESULT hr = res->QueryInterface(IID_PPV_ARGS(&tex));
      if (FAILED(hr)) return hr;
      ComPtr<ID3D10Texture3D> w;
      hr = wrap_object<D3D10Texture3D>(tex.Get(), w.GetAddressOf(), ctx_.Get());
      return SUCCEEDED(hr) ? w->QueryInterface(riid, out) : hr;
    }
    default:
      return E_NOINTERFACE;
  }
}

HRESULT STDMETHODCALLTYPE D3D10Device::QueryInterface(REFIID riid, void **ppvObject) {
  if (!ppvObject) return E_POINTER;
  *ppvObject = nullptr;
  if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D10Device) || riid == __uuidof(ID3D10Device1)) {
    *ppvObject = static_cast<ID3D10Device1 *>(this);
    AddRef();
    return S_OK;
  }
  if (riid == __uuidof(ID3D10Multithread)) {
    *ppvObject = static_cast<ID3D10Multithread *>(this);
    AddRef();
    return S_OK;
  }
  return dev_->QueryInterface(riid, ppvObject);
}

ULONG STDMETHODCALLTYPE D3D10Device::AddRef() {
  return ref_.fetch_add(1, std::memory_order_relaxed) + 1;
}

ULONG STDMETHODCALLTYPE D3D10Device::Release() {
  ULONG n = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (n == 0)
    delete this;
  return n;
}

void STDMETHODCALLTYPE D3D10Device::Enter() {
  if (mt_protected_.load(std::memory_order_acquire))
    EnterCriticalSection(&mt_cs_);
}

void STDMETHODCALLTYPE D3D10Device::Leave() {
  if (mt_protected_.load(std::memory_order_acquire))
    LeaveCriticalSection(&mt_cs_);
}

WINBOOL STDMETHODCALLTYPE D3D10Device::SetMultithreadProtected(WINBOOL bMTProtect) {
  bool prev = mt_protected_.exchange(bMTProtect != FALSE, std::memory_order_acq_rel);
  ComPtr<ID3D10Multithread> d11_mt;
  if (SUCCEEDED(dev_->QueryInterface(IID_PPV_ARGS(&d11_mt))))
    d11_mt->SetMultithreadProtected(bMTProtect);
  return prev ? TRUE : FALSE;
}

WINBOOL STDMETHODCALLTYPE D3D10Device::GetMultithreadProtected() {
  return mt_protected_.load(std::memory_order_acquire) ? TRUE : FALSE;
}

#define OBELISK_D3D10_SLOTS(P, Method, Wrapper, D3D10Iface, D3D11Iface, Slots, ...)                         \
  void STDMETHODCALLTYPE D3D10Device::P##Set##Method(UINT start, UINT count, D3D10Iface *const *in) {       \
    set_to_d3d11<Wrapper, Slots, D3D11Iface>(start, count, in, [this](UINT s, UINT n, D3D11Iface *const *o) { \
      ctx_->P##Set##Method(s, n, o);                                                                        \
    });                                                                                                     \
  }                                                                                                         \
  void STDMETHODCALLTYPE D3D10Device::P##Get##Method(UINT start, UINT count, D3D10Iface **out) {            \
    get_from_d3d11<Wrapper, Slots, D3D11Iface>(                                                             \
        this, start, count, out,                                                                            \
        [this](UINT s, UINT n, D3D11Iface **o) { ctx_->P##Get##Method(s, n, o); } __VA_OPT__(, ) __VA_ARGS__ \
    );                                                                                                      \
  }

#define OBELISK_D3D10_STAGE(P, Kind)                                                                        \
  OBELISK_D3D10_SLOTS(P, ConstantBuffers, D3D10Buffer, ID3D10Buffer, ID3D11Buffer,                          \
                      D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT, ctx_.Get())                        \
  OBELISK_D3D10_SLOTS(P, ShaderResources, D3D10SRV, ID3D10ShaderResourceView, ID3D11ShaderResourceView,     \
                      D3D10_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)                                         \
  OBELISK_D3D10_SLOTS(P, Samplers, D3D10SamplerState, ID3D10SamplerState, ID3D11SamplerState,               \
                      D3D10_COMMONSHADER_SAMPLER_SLOT_COUNT)                                                \
  void STDMETHODCALLTYPE D3D10Device::P##SetShader(ID3D10##Kind##Shader *shader) {                          \
    ctx_->P##SetShader(unwrap_d3d11<D3D10##Kind##Shader>(shader), nullptr, 0);                              \
  }                                                                                                         \
  void STDMETHODCALLTYPE D3D10Device::P##GetShader(ID3D10##Kind##Shader **out) {                            \
    if (!out) return;                                                                                       \
    *out = nullptr;                                                                                         \
    ComPtr<ID3D11##Kind##Shader> sh;                                                                        \
    ctx_->P##GetShader(&sh, nullptr, nullptr);                                                              \
    if (sh) wrap_object<D3D10##Kind##Shader>(sh.Get(), out);                                                \
  }

OBELISK_D3D10_STAGE(VS, Vertex)
OBELISK_D3D10_STAGE(PS, Pixel)
OBELISK_D3D10_STAGE(GS, Geometry)

#undef OBELISK_D3D10_STAGE
#undef OBELISK_D3D10_SLOTS

void STDMETHODCALLTYPE D3D10Device::DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) {
  ctx_->DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation);
}

void STDMETHODCALLTYPE D3D10Device::Draw(UINT VertexCount, UINT StartVertexLocation) {
  ctx_->Draw(VertexCount, StartVertexLocation);
}

void STDMETHODCALLTYPE D3D10Device::IASetInputLayout(ID3D10InputLayout *pInputLayout) {
  ctx_->IASetInputLayout(unwrap_d3d11<D3D10InputLayout>(pInputLayout));
}

void STDMETHODCALLTYPE D3D10Device::IASetVertexBuffers(
    UINT StartSlot, UINT NumBuffers, ID3D10Buffer *const *ppVertexBuffers, const UINT *pStrides, const UINT *pOffsets
) {
  const UINT max_slots = fl_ >= D3D_FEATURE_LEVEL_10_1
      ? D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
      : D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  if (StartSlot >= max_slots || !NumBuffers) return;
  NumBuffers = std::min(NumBuffers, max_slots - StartSlot);

  ID3D11Buffer *d11_bufs[D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
  for (UINT i = 0; i < NumBuffers; i++)
    d11_bufs[i] = ppVertexBuffers ? unwrap_d3d11<D3D10Buffer>(ppVertexBuffers[i]) : nullptr;

  ctx_->IASetVertexBuffers(StartSlot, NumBuffers, d11_bufs, pStrides, pOffsets);
}

void STDMETHODCALLTYPE D3D10Device::IASetIndexBuffer(ID3D10Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset) {
  ctx_->IASetIndexBuffer(unwrap_d3d11<D3D10Buffer>(pIndexBuffer), Format, Offset);
}

void STDMETHODCALLTYPE D3D10Device::DrawIndexedInstanced(
    UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation,
    UINT StartInstanceLocation
) {
  ctx_->DrawIndexedInstanced(
      IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation
  );
}

void STDMETHODCALLTYPE D3D10Device::DrawInstanced(
    UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation
) {
  ctx_->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE D3D10Device::IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY Topology) {
  ctx_->IASetPrimitiveTopology(Topology);
}

void STDMETHODCALLTYPE D3D10Device::SetPredication(ID3D10Predicate *pPredicate, WINBOOL PredicateValue) {
  if (pPredicate) {
    ComPtr<ID3D11Predicate> pred;
    if (SUCCEEDED(pPredicate->QueryInterface(IID_PPV_ARGS(&pred)))) {
      ctx_->SetPredication(pred.Get(), PredicateValue);
    } else {
      auto *q = unwrap_d3d11<D3D10Query>(pPredicate);
      ctx_->SetPredication(reinterpret_cast<ID3D11Predicate *>(q), PredicateValue);
    }
  } else {
    ctx_->SetPredication(nullptr, PredicateValue);
  }
}

void STDMETHODCALLTYPE D3D10Device::OMSetRenderTargets(
    UINT NumViews, ID3D10RenderTargetView *const *ppRenderTargetViews, ID3D10DepthStencilView *pDepthStencilView
) {
  ID3D11RenderTargetView *d11_views[D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT];
  NumViews = std::min<UINT>(NumViews, D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT);
  for (UINT i = 0; i < NumViews; i++)
    d11_views[i] = ppRenderTargetViews ? unwrap_d3d11<D3D10RTV>(ppRenderTargetViews[i]) : nullptr;

  ctx_->OMSetRenderTargets(NumViews, d11_views, unwrap_d3d11<D3D10DSV>(pDepthStencilView));
}

void STDMETHODCALLTYPE D3D10Device::OMSetBlendState(
    ID3D10BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask
) {
  ctx_->OMSetBlendState(unwrap_d3d11<D3D10BlendState>(pBlendState), BlendFactor, SampleMask);
}

void STDMETHODCALLTYPE D3D10Device::OMSetDepthStencilState(
    ID3D10DepthStencilState *pDepthStencilState, UINT StencilRef
) {
  ctx_->OMSetDepthStencilState(unwrap_d3d11<D3D10DepthStencilState>(pDepthStencilState), StencilRef);
}

void STDMETHODCALLTYPE D3D10Device::SOSetTargets(
    UINT NumBuffers, ID3D10Buffer *const *ppSOTargets, const UINT *pOffsets
) {
  ID3D11Buffer *d11_bufs[D3D10_SO_BUFFER_SLOT_COUNT];
  NumBuffers = std::min<UINT>(NumBuffers, D3D10_SO_BUFFER_SLOT_COUNT);
  for (UINT i = 0; i < NumBuffers; i++) {
    d11_bufs[i] = ppSOTargets ? unwrap_d3d11<D3D10Buffer>(ppSOTargets[i]) : nullptr;
    so_offsets_[i] = pOffsets ? pOffsets[i] : 0;
  }
  for (UINT i = NumBuffers; i < D3D10_SO_BUFFER_SLOT_COUNT; i++)
    so_offsets_[i] = 0;
  ctx_->SOSetTargets(NumBuffers, d11_bufs, pOffsets);
}

void STDMETHODCALLTYPE D3D10Device::DrawAuto() {
  ctx_->DrawAuto();
}

void STDMETHODCALLTYPE D3D10Device::RSSetState(ID3D10RasterizerState *pRasterizerState) {
  ctx_->RSSetState(unwrap_d3d11<D3D10RasterizerState>(pRasterizerState));
}

void STDMETHODCALLTYPE D3D10Device::RSSetViewports(UINT NumViewports, const D3D10_VIEWPORT *pViewports) {
  D3D11_VIEWPORT vp[D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
  if (NumViewports > D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) return;
  for (UINT i = 0; i < NumViewports; i++) {
    const auto &v = pViewports[i];
    vp[i] = {FLOAT(v.TopLeftX), FLOAT(v.TopLeftY), FLOAT(v.Width), FLOAT(v.Height), v.MinDepth, v.MaxDepth};
  }
  ctx_->RSSetViewports(NumViewports, vp);
}

void STDMETHODCALLTYPE D3D10Device::RSSetScissorRects(UINT NumRects, const D3D10_RECT *pRects) {
  ctx_->RSSetScissorRects(NumRects, pRects);
}

void STDMETHODCALLTYPE D3D10Device::CopySubresourceRegion(
    ID3D10Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ,
    ID3D10Resource *pSrcResource, UINT SrcSubresource, const D3D10_BOX *pSrcBox
) {
  auto dst = unwrap_resource(pDstResource);
  auto src = unwrap_resource(pSrcResource);
  if (!copies_into(GetFeatureLevel(), dst.Get())) return;
  ctx_->CopySubresourceRegion(
      dst.Get(), DstSubresource, DstX, DstY, DstZ, src.Get(), SrcSubresource,
      reinterpret_cast<const D3D11_BOX *>(pSrcBox)
  );
}

void STDMETHODCALLTYPE D3D10Device::CopyResource(ID3D10Resource *pDstResource, ID3D10Resource *pSrcResource) {
  auto dst = unwrap_resource(pDstResource);
  auto src = unwrap_resource(pSrcResource);
  if (!copies_into(GetFeatureLevel(), dst.Get())) return;
  ctx_->CopyResource(dst.Get(), src.Get());
}

void STDMETHODCALLTYPE D3D10Device::UpdateSubresource(
    ID3D10Resource *pDstResource, UINT DstSubresource, const D3D10_BOX *pDstBox,
    const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch
) {
  auto dst = unwrap_resource(pDstResource);
  ctx_->UpdateSubresource(
      dst.Get(), DstSubresource, reinterpret_cast<const D3D11_BOX *>(pDstBox), pSrcData, SrcRowPitch, SrcDepthPitch
  );
}

void STDMETHODCALLTYPE D3D10Device::ClearRenderTargetView(
    ID3D10RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4]
) {
  ctx_->ClearRenderTargetView(unwrap_d3d11<D3D10RTV>(pRenderTargetView), ColorRGBA);
}

void STDMETHODCALLTYPE D3D10Device::ClearDepthStencilView(
    ID3D10DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil
) {
  ctx_->ClearDepthStencilView(unwrap_d3d11<D3D10DSV>(pDepthStencilView), ClearFlags, Depth, Stencil);
}

void STDMETHODCALLTYPE D3D10Device::GenerateMips(ID3D10ShaderResourceView *pShaderResourceView) {
  ctx_->GenerateMips(unwrap_d3d11<D3D10SRV>(pShaderResourceView));
}

void STDMETHODCALLTYPE D3D10Device::ResolveSubresource(
    ID3D10Resource *pDstResource, UINT DstSubresource, ID3D10Resource *pSrcResource, UINT SrcSubresource,
    DXGI_FORMAT Format
) {
  auto dst = unwrap_resource(pDstResource);
  auto src = unwrap_resource(pSrcResource);
  ctx_->ResolveSubresource(dst.Get(), DstSubresource, src.Get(), SrcSubresource, Format);
}

void STDMETHODCALLTYPE D3D10Device::IAGetInputLayout(ID3D10InputLayout **ppInputLayout) {
  if (!ppInputLayout) return;
  *ppInputLayout = nullptr;
  ComPtr<ID3D11InputLayout> ia;
  ctx_->IAGetInputLayout(&ia);
  if (ia) wrap_object<D3D10InputLayout>(ia.Get(), ppInputLayout);
}

void STDMETHODCALLTYPE D3D10Device::IAGetVertexBuffers(
    UINT StartSlot, UINT NumBuffers, ID3D10Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets
) {
  const UINT max_slots = fl_ >= D3D_FEATURE_LEVEL_10_1
      ? D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
      : D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  const UINT there = StartSlot < max_slots ? std::min(NumBuffers, max_slots - StartSlot) : 0;
  ID3D11Buffer *d11_bufs[D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT]{};
  if (there)
    ctx_->IAGetVertexBuffers(StartSlot, there, ppVertexBuffers ? d11_bufs : nullptr, pStrides, pOffsets);
  for (UINT i = 0; i < NumBuffers; i++) {
    if (ppVertexBuffers) {
      ppVertexBuffers[i] = nullptr;
      if (i < there && d11_bufs[i]) {
        wrap_object<D3D10Buffer>(d11_bufs[i], &ppVertexBuffers[i], ctx_.Get());
        d11_bufs[i]->Release();
      }
    }
    if (i >= there && pStrides) pStrides[i] = 0;
    if (i >= there && pOffsets) pOffsets[i] = 0;
  }
}

void STDMETHODCALLTYPE D3D10Device::IAGetIndexBuffer(
    ID3D10Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset
) {
  ComPtr<ID3D11Buffer> buf;
  ctx_->IAGetIndexBuffer(pIndexBuffer ? &buf : nullptr, Format, Offset);
  if (pIndexBuffer) {
    *pIndexBuffer = nullptr;
    if (buf) wrap_object<D3D10Buffer>(buf.Get(), pIndexBuffer, ctx_.Get());
  }
}

void STDMETHODCALLTYPE D3D10Device::IAGetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY *pTopology) {
  if (!pTopology) return;
  D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
  ctx_->IAGetPrimitiveTopology(&topo);
  *pTopology = topo < D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST
      ? D3D10_PRIMITIVE_TOPOLOGY(topo)
      : D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
}

void STDMETHODCALLTYPE D3D10Device::GetPredication(ID3D10Predicate **ppPredicate, WINBOOL *pPredicateValue) {
  ComPtr<ID3D11Predicate> pred;
  ctx_->GetPredication(ppPredicate ? &pred : nullptr, pPredicateValue);
  if (!ppPredicate) return;
  *ppPredicate = nullptr;
  if (pred) wrap_object<D3D10Query>(pred.Get(), ppPredicate, ctx_.Get());
}

void STDMETHODCALLTYPE D3D10Device::OMGetRenderTargets(
    UINT NumViews, ID3D10RenderTargetView **ppRenderTargetViews, ID3D10DepthStencilView **ppDepthStencilView
) {
  ComPtr<ID3D11DepthStencilView> dsv;
  ID3D11DepthStencilView **dsv_ptr = ppDepthStencilView ? dsv.GetAddressOf() : nullptr;
  if (ppRenderTargetViews) {
    get_from_d3d11<D3D10RTV, D3D10_SIMULTANEOUS_RENDER_TARGET_COUNT, ID3D11RenderTargetView>(
        this, 0, NumViews, ppRenderTargetViews,
        [&](UINT, UINT count, ID3D11RenderTargetView **objects) {
          ctx_->OMGetRenderTargets(count, objects, dsv_ptr);
        }
    );
  } else if (dsv_ptr) {
    ctx_->OMGetRenderTargets(0, nullptr, dsv_ptr);
  }
  if (ppDepthStencilView) {
    *ppDepthStencilView = nullptr;
    if (dsv) wrap_object<D3D10DSV>(dsv.Get(), ppDepthStencilView);
  }
}

void STDMETHODCALLTYPE D3D10Device::OMGetBlendState(
    ID3D10BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask
) {
  ComPtr<ID3D11BlendState> state;
  ctx_->OMGetBlendState(ppBlendState ? &state : nullptr, BlendFactor, pSampleMask);
  if (ppBlendState) {
    *ppBlendState = nullptr;
    if (state) wrap_object<D3D10BlendState>(state.Get(), ppBlendState);
  }
}

void STDMETHODCALLTYPE D3D10Device::OMGetDepthStencilState(
    ID3D10DepthStencilState **ppDepthStencilState, UINT *pStencilRef
) {
  ComPtr<ID3D11DepthStencilState> state;
  ctx_->OMGetDepthStencilState(ppDepthStencilState ? &state : nullptr, pStencilRef);
  if (ppDepthStencilState) {
    *ppDepthStencilState = nullptr;
    if (state) wrap_object<D3D10DepthStencilState>(state.Get(), ppDepthStencilState);
  }
}

void STDMETHODCALLTYPE D3D10Device::SOGetTargets(UINT NumBuffers, ID3D10Buffer **ppSOTargets, UINT *pOffsets) {
  const UINT there = std::min<UINT>(NumBuffers, D3D10_SO_BUFFER_SLOT_COUNT);
  ID3D11Buffer *d11_bufs[D3D10_SO_BUFFER_SLOT_COUNT]{};
  if (ppSOTargets && there) ctx_->SOGetTargets(there, d11_bufs);
  for (UINT i = 0; i < NumBuffers; i++) {
    if (ppSOTargets) {
      ppSOTargets[i] = nullptr;
      if (i < there && d11_bufs[i]) {
        wrap_object<D3D10Buffer>(d11_bufs[i], &ppSOTargets[i], ctx_.Get());
        d11_bufs[i]->Release();
      }
    }
    if (pOffsets) pOffsets[i] = i < D3D10_SO_BUFFER_SLOT_COUNT ? so_offsets_[i] : 0;
  }
}

void STDMETHODCALLTYPE D3D10Device::RSGetState(ID3D10RasterizerState **ppRasterizerState) {
  if (!ppRasterizerState) return;
  *ppRasterizerState = nullptr;
  ComPtr<ID3D11RasterizerState> state;
  ctx_->RSGetState(&state);
  if (state) wrap_object<D3D10RasterizerState>(state.Get(), ppRasterizerState);
}

void STDMETHODCALLTYPE D3D10Device::RSGetViewports(UINT *NumViewports, D3D10_VIEWPORT *pViewports) {
  if (!NumViewports) return;
  D3D11_VIEWPORT vp[D3D10_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
  const UINT requested = *NumViewports;
  UINT available = std::size(vp);
  ctx_->RSGetViewports(&available, pViewports ? vp : nullptr);
  *NumViewports = pViewports ? std::min(requested, available) : available;
  if (pViewports) {
    for (UINT i = 0; i < *NumViewports; i++)
      pViewports[i] = {INT(vp[i].TopLeftX), INT(vp[i].TopLeftY), UINT(vp[i].Width), UINT(vp[i].Height),
                       vp[i].MinDepth, vp[i].MaxDepth};
    std::fill(pViewports + *NumViewports, pViewports + requested, D3D10_VIEWPORT{});
  }
}

void STDMETHODCALLTYPE D3D10Device::RSGetScissorRects(UINT *NumRects, D3D10_RECT *pRects) {
  if (!NumRects) return;
  const UINT requested = *NumRects;
  ctx_->RSGetScissorRects(NumRects, pRects);
  if (pRects) *NumRects = std::min(requested, *NumRects);
}

HRESULT STDMETHODCALLTYPE D3D10Device::GetDeviceRemovedReason() {
  return dev_->GetDeviceRemovedReason();
}

HRESULT STDMETHODCALLTYPE D3D10Device::SetExceptionMode(UINT RaiseFlags) {
  return dev_->SetExceptionMode(RaiseFlags);
}

UINT STDMETHODCALLTYPE D3D10Device::GetExceptionMode() {
  return dev_->GetExceptionMode();
}

HRESULT STDMETHODCALLTYPE D3D10Device::GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) {
  return dev_->GetPrivateData(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE D3D10Device::SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) {
  return dev_->SetPrivateData(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE D3D10Device::SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) {
  return dev_->SetPrivateDataInterface(guid, pData);
}

void STDMETHODCALLTYPE D3D10Device::ClearState() {
  std::fill(std::begin(so_offsets_), std::end(so_offsets_), 0u);
  ctx_->ClearState();
}

void STDMETHODCALLTYPE D3D10Device::Flush() {
  ctx_->Flush();
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateBuffer(
    const D3D10_BUFFER_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Buffer **ppBuffer
) {
  init_return_ptr(ppBuffer);
  if (!pDesc) return E_INVALIDARG;
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = pDesc->ByteWidth;
  d.Usage = D3D11_USAGE(pDesc->Usage);
  d.BindFlags = pDesc->BindFlags;
  d.CPUAccessFlags = pDesc->CPUAccessFlags;
  if (FAILED(convert_d3d10_misc_flags(pDesc->MiscFlags, d.MiscFlags))) return E_INVALIDARG;
  ComPtr<ID3D11Buffer> obj;
  HRESULT hr = dev_->CreateBuffer(
      &d, reinterpret_cast<const D3D11_SUBRESOURCE_DATA *>(pInitialData), ppBuffer ? &obj : nullptr
  );
  if (hr != S_OK || !ppBuffer) return hr;
  return wrap_object<D3D10Buffer>(obj.Get(), ppBuffer, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateTexture1D(
    const D3D10_TEXTURE1D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture1D **ppTexture1D
) {
  init_return_ptr(ppTexture1D);
  if (!pDesc) return E_INVALIDARG;
  D3D11_TEXTURE1D_DESC d{};
  d.Width = pDesc->Width;
  d.MipLevels = pDesc->MipLevels;
  d.ArraySize = pDesc->ArraySize;
  d.Format = pDesc->Format;
  d.Usage = D3D11_USAGE(pDesc->Usage);
  d.BindFlags = pDesc->BindFlags;
  d.CPUAccessFlags = pDesc->CPUAccessFlags;
  if (FAILED(convert_d3d10_misc_flags(pDesc->MiscFlags, d.MiscFlags))) return E_INVALIDARG;
  ComPtr<ID3D11Texture1D> obj;
  HRESULT hr = dev_->CreateTexture1D(
      &d, reinterpret_cast<const D3D11_SUBRESOURCE_DATA *>(pInitialData), ppTexture1D ? &obj : nullptr
  );
  if (hr != S_OK || !ppTexture1D) return hr;
  return wrap_object<D3D10Texture1D>(obj.Get(), ppTexture1D, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateTexture2D(
    const D3D10_TEXTURE2D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture2D **ppTexture2D
) {
  init_return_ptr(ppTexture2D);
  if (!pDesc) return E_INVALIDARG;
  D3D11_TEXTURE2D_DESC d{};
  d.Width = pDesc->Width;
  d.Height = pDesc->Height;
  d.MipLevels = pDesc->MipLevels;
  d.ArraySize = pDesc->ArraySize;
  d.Format = pDesc->Format;
  d.SampleDesc = pDesc->SampleDesc;
  d.Usage = D3D11_USAGE(pDesc->Usage);
  d.BindFlags = pDesc->BindFlags;
  d.CPUAccessFlags = pDesc->CPUAccessFlags;
  if (FAILED(convert_d3d10_misc_flags(pDesc->MiscFlags, d.MiscFlags))) return E_INVALIDARG;
  ComPtr<ID3D11Texture2D> obj;
  HRESULT hr = dev_->CreateTexture2D(
      &d, reinterpret_cast<const D3D11_SUBRESOURCE_DATA *>(pInitialData), ppTexture2D ? &obj : nullptr
  );
  if (hr != S_OK || !ppTexture2D) return hr;
  return wrap_object<D3D10Texture2D>(obj.Get(), ppTexture2D, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateTexture3D(
    const D3D10_TEXTURE3D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture3D **ppTexture3D
) {
  init_return_ptr(ppTexture3D);
  if (!pDesc) return E_INVALIDARG;
  D3D11_TEXTURE3D_DESC d{};
  d.Width = pDesc->Width;
  d.Height = pDesc->Height;
  d.Depth = pDesc->Depth;
  d.MipLevels = pDesc->MipLevels;
  d.Format = pDesc->Format;
  d.Usage = D3D11_USAGE(pDesc->Usage);
  d.BindFlags = pDesc->BindFlags;
  d.CPUAccessFlags = pDesc->CPUAccessFlags;
  if (FAILED(convert_d3d10_misc_flags(pDesc->MiscFlags, d.MiscFlags))) return E_INVALIDARG;
  ComPtr<ID3D11Texture3D> obj;
  HRESULT hr = dev_->CreateTexture3D(
      &d, reinterpret_cast<const D3D11_SUBRESOURCE_DATA *>(pInitialData), ppTexture3D ? &obj : nullptr
  );
  if (hr != S_OK || !ppTexture3D) return hr;
  return wrap_object<D3D10Texture3D>(obj.Get(), ppTexture3D, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateShaderResourceView(
    ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D10ShaderResourceView **ppSRView
) {
  init_return_ptr(ppSRView);
  auto res = unwrap_resource(pResource);
  if (!res) return E_INVALIDARG;
  ComPtr<ID3D11ShaderResourceView> obj;
  HRESULT hr = dev_->CreateShaderResourceView(
      res.Get(), reinterpret_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(pDesc), ppSRView ? &obj : nullptr
  );
  if (hr != S_OK || !ppSRView) return hr;
  return wrap_object<D3D10SRV>(obj.Get(), ppSRView);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateRenderTargetView(
    ID3D10Resource *pResource, const D3D10_RENDER_TARGET_VIEW_DESC *pDesc, ID3D10RenderTargetView **ppRTView
) {
  init_return_ptr(ppRTView);
  auto res = unwrap_resource(pResource);
  if (!res) return E_INVALIDARG;
  ComPtr<ID3D11RenderTargetView> obj;
  HRESULT hr = dev_->CreateRenderTargetView(
      res.Get(), reinterpret_cast<const D3D11_RENDER_TARGET_VIEW_DESC *>(pDesc), ppRTView ? &obj : nullptr
  );
  if (hr != S_OK || !ppRTView) return hr;
  return wrap_object<D3D10RTV>(obj.Get(), ppRTView);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateDepthStencilView(
    ID3D10Resource *pResource, const D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D10DepthStencilView **ppDepthStencilView
) {
  init_return_ptr(ppDepthStencilView);
  auto res = unwrap_resource(pResource);
  if (!res) return E_INVALIDARG;
  static_assert(sizeof(D3D10_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D10_DEPTH_STENCIL_VIEW_DESC, Texture1D) ==
                sizeof(D3D11_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D11_DEPTH_STENCIL_VIEW_DESC, Texture1D));
  D3D11_DEPTH_STENCIL_VIEW_DESC d{};
  if (pDesc) {
    d.Format = pDesc->Format;
    d.ViewDimension = D3D11_DSV_DIMENSION(pDesc->ViewDimension);
    memcpy(&d.Texture1D, &pDesc->Texture1D, sizeof(d) - offsetof(D3D11_DEPTH_STENCIL_VIEW_DESC, Texture1D));
  }
  ComPtr<ID3D11DepthStencilView> obj;
  HRESULT hr = dev_->CreateDepthStencilView(
      res.Get(), pDesc ? &d : nullptr, ppDepthStencilView ? &obj : nullptr
  );
  if (hr != S_OK || !ppDepthStencilView) return hr;
  return wrap_object<D3D10DSV>(obj.Get(), ppDepthStencilView);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateInputLayout(
    const D3D10_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements,
    const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D10InputLayout **ppInputLayout
) {
  static_assert(sizeof(D3D10_INPUT_ELEMENT_DESC) == sizeof(D3D11_INPUT_ELEMENT_DESC));
  init_return_ptr(ppInputLayout);
  ComPtr<ID3D11InputLayout> obj;
  HRESULT hr = dev_->CreateInputLayout(
      reinterpret_cast<const D3D11_INPUT_ELEMENT_DESC *>(pInputElementDescs), NumElements,
      pShaderBytecodeWithInputSignature, BytecodeLength, ppInputLayout ? &obj : nullptr
  );
  if (hr != S_OK || !ppInputLayout) return hr;
  return wrap_object<D3D10InputLayout>(obj.Get(), ppInputLayout);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateVertexShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10VertexShader **ppVertexShader
) {
  init_return_ptr(ppVertexShader);
  ComPtr<ID3D11VertexShader> obj;
  HRESULT hr = dev_->CreateVertexShader(pShaderBytecode, BytecodeLength, nullptr, ppVertexShader ? &obj : nullptr);
  if (hr != S_OK || !ppVertexShader) return hr;
  return wrap_object<D3D10VertexShader>(obj.Get(), ppVertexShader);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateGeometryShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10GeometryShader **ppGeometryShader
) {
  init_return_ptr(ppGeometryShader);
  ComPtr<ID3D11GeometryShader> obj;
  HRESULT hr = dev_->CreateGeometryShader(pShaderBytecode, BytecodeLength, nullptr, ppGeometryShader ? &obj : nullptr);
  if (hr != S_OK || !ppGeometryShader) return hr;
  return wrap_object<D3D10GeometryShader>(obj.Get(), ppGeometryShader);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateGeometryShaderWithStreamOutput(
    const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D10_SO_DECLARATION_ENTRY *pSODeclaration,
    UINT NumEntries, UINT OutputStreamStride, ID3D10GeometryShader **ppGeometryShader
) {
  init_return_ptr(ppGeometryShader);
  if (!pSODeclaration != !NumEntries) return E_INVALIDARG;
  bool one_slot = NumEntries && std::all_of(pSODeclaration, pSODeclaration + NumEntries, [](auto &entry) {
                    return entry.OutputSlot == 0;
                  });
  if (!one_slot && OutputStreamStride) return E_INVALIDARG;

  std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
  entries.reserve(NumEntries);
  for (auto &e : std::span(pSODeclaration, NumEntries))
    entries.push_back({0, e.SemanticName, e.SemanticIndex, e.StartComponent, e.ComponentCount, e.OutputSlot});

  ComPtr<ID3D11GeometryShader> obj;
  HRESULT hr = dev_->CreateGeometryShaderWithStreamOutput(
      pShaderBytecode, BytecodeLength, entries.data(), UINT(entries.size()),
      one_slot ? &OutputStreamStride : nullptr, one_slot ? 1u : 0u, 0, nullptr,
      ppGeometryShader ? &obj : nullptr
  );
  if (hr != S_OK || !ppGeometryShader) return hr;
  return wrap_object<D3D10GeometryShader>(obj.Get(), ppGeometryShader);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreatePixelShader(
    const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10PixelShader **ppPixelShader
) {
  init_return_ptr(ppPixelShader);
  ComPtr<ID3D11PixelShader> obj;
  HRESULT hr = dev_->CreatePixelShader(pShaderBytecode, BytecodeLength, nullptr, ppPixelShader ? &obj : nullptr);
  if (hr != S_OK || !ppPixelShader) return hr;
  return wrap_object<D3D10PixelShader>(obj.Get(), ppPixelShader);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateBlendState(
    const D3D10_BLEND_DESC *pBlendStateDesc, ID3D10BlendState **ppBlendState
) {
  init_return_ptr(ppBlendState);
  if (!pBlendStateDesc) return E_INVALIDARG;
  D3D11_BLEND_DESC d{};
  d.AlphaToCoverageEnable = pBlendStateDesc->AlphaToCoverageEnable;
  d.IndependentBlendEnable = FALSE;
  for (unsigned i = 0; i < 8; i++) {
    d.IndependentBlendEnable |=
        bool(pBlendStateDesc->BlendEnable[i]) != bool(pBlendStateDesc->BlendEnable[0]) ||
        pBlendStateDesc->RenderTargetWriteMask[i] != pBlendStateDesc->RenderTargetWriteMask[0];
    d.RenderTarget[i].BlendEnable = pBlendStateDesc->BlendEnable[i];
    d.RenderTarget[i].SrcBlend = D3D11_BLEND(pBlendStateDesc->SrcBlend);
    d.RenderTarget[i].DestBlend = D3D11_BLEND(pBlendStateDesc->DestBlend);
    d.RenderTarget[i].BlendOp = D3D11_BLEND_OP(pBlendStateDesc->BlendOp);
    d.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND(pBlendStateDesc->SrcBlendAlpha);
    d.RenderTarget[i].DestBlendAlpha = D3D11_BLEND(pBlendStateDesc->DestBlendAlpha);
    d.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP(pBlendStateDesc->BlendOpAlpha);
    d.RenderTarget[i].RenderTargetWriteMask = pBlendStateDesc->RenderTargetWriteMask[i];
  }
  ComPtr<ID3D11BlendState> obj;
  HRESULT hr = dev_->CreateBlendState(&d, ppBlendState ? &obj : nullptr);
  if (hr != S_OK || !ppBlendState) return hr;
  return wrap_object<D3D10BlendState>(obj.Get(), ppBlendState);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateDepthStencilState(
    const D3D10_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D10DepthStencilState **ppDepthStencilState
) {
  init_return_ptr(ppDepthStencilState);
  ComPtr<ID3D11DepthStencilState> obj;
  HRESULT hr = dev_->CreateDepthStencilState(
      reinterpret_cast<const D3D11_DEPTH_STENCIL_DESC *>(pDepthStencilDesc),
      ppDepthStencilState ? &obj : nullptr
  );
  if (hr != S_OK || !ppDepthStencilState) return hr;
  return wrap_object<D3D10DepthStencilState>(obj.Get(), ppDepthStencilState);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateRasterizerState(
    const D3D10_RASTERIZER_DESC *pRasterizerDesc, ID3D10RasterizerState **ppRasterizerState
) {
  init_return_ptr(ppRasterizerState);
  ComPtr<ID3D11RasterizerState> obj;
  HRESULT hr = dev_->CreateRasterizerState(
      reinterpret_cast<const D3D11_RASTERIZER_DESC *>(pRasterizerDesc),
      ppRasterizerState ? &obj : nullptr
  );
  if (hr == D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS)
    return D3D10_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS;
  if (hr != S_OK || !ppRasterizerState) return hr;
  return wrap_object<D3D10RasterizerState>(obj.Get(), ppRasterizerState);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateSamplerState(
    const D3D10_SAMPLER_DESC *pSamplerDesc, ID3D10SamplerState **ppSamplerState
) {
  static_assert(sizeof(D3D10_SAMPLER_DESC) == sizeof(D3D11_SAMPLER_DESC));
  init_return_ptr(ppSamplerState);
  if (!pSamplerDesc) return E_INVALIDARG;
  ComPtr<ID3D11SamplerState> obj;
  HRESULT hr = dev_->CreateSamplerState(
      reinterpret_cast<const D3D11_SAMPLER_DESC *>(pSamplerDesc), ppSamplerState ? &obj : nullptr
  );
  if (hr != S_OK || !ppSamplerState) return hr;
  return wrap_object<D3D10SamplerState>(obj.Get(), ppSamplerState);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateQuery(const D3D10_QUERY_DESC *pQueryDesc, ID3D10Query **ppQuery) {
  static_assert(sizeof(D3D10_QUERY_DESC) == sizeof(D3D11_QUERY_DESC));
  init_return_ptr(ppQuery);
  if (!pQueryDesc || UINT(pQueryDesc->Query) > D3D10_QUERY_SO_OVERFLOW_PREDICATE)
    return E_INVALIDARG;
  ComPtr<ID3D11Query> obj;
  HRESULT hr = dev_->CreateQuery(
      reinterpret_cast<const D3D11_QUERY_DESC *>(pQueryDesc), ppQuery ? &obj : nullptr
  );
  if (hr != S_OK || !ppQuery) return hr;
  return wrap_object<D3D10Query>(obj.Get(), ppQuery, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreatePredicate(
    const D3D10_QUERY_DESC *pPredicateDesc, ID3D10Predicate **ppPredicate
) {
  init_return_ptr(ppPredicate);
  if (!pPredicateDesc) return E_INVALIDARG;
  ComPtr<ID3D11Predicate> obj;
  HRESULT hr = dev_->CreatePredicate(
      reinterpret_cast<const D3D11_QUERY_DESC *>(pPredicateDesc), ppPredicate ? &obj : nullptr
  );
  if (hr != S_OK || !ppPredicate) return hr;
  return wrap_object<D3D10Query>(obj.Get(), ppPredicate, ctx_.Get());
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateCounter(
    const D3D10_COUNTER_DESC *pCounterDesc, ID3D10Counter **ppCounter
) {
  init_return_ptr(ppCounter);
  if (!pCounterDesc || UINT(pCounterDesc->Counter) > D3D10_COUNTER_TEXTURE_CACHE_HIT_RATE)
    return E_INVALIDARG;
  return DXGI_ERROR_UNSUPPORTED;
}

HRESULT STDMETHODCALLTYPE D3D10Device::CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) {
  HRESULT hr = dev_->CheckFormatSupport(Format, pFormatSupport);
  if (pFormatSupport)
    *pFormatSupport &= D3D10_FORMAT_SUPPORT_BACK_BUFFER_CAST * 2 - 1;
  return hr;
}

HRESULT STDMETHODCALLTYPE D3D10Device::CheckMultisampleQualityLevels(
    DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels
) {
  return dev_->CheckMultisampleQualityLevels(Format, SampleCount, pNumQualityLevels);
}

void STDMETHODCALLTYPE D3D10Device::CheckCounterInfo(D3D10_COUNTER_INFO *pCounterInfo) {
  if (!pCounterInfo) return;
  pCounterInfo->LastDeviceDependentCounter = D3D10_COUNTER(0);
  pCounterInfo->NumSimultaneousCounters = 0;
  pCounterInfo->NumDetectableParallelUnits = 0;
}

HRESULT STDMETHODCALLTYPE D3D10Device::CheckCounter(
    const D3D10_COUNTER_DESC *pDesc, D3D10_COUNTER_TYPE *, UINT *, char *, UINT *, char *, UINT *, char *, UINT *
) {
  if (!pDesc || UINT(pDesc->Counter) > D3D10_COUNTER_TEXTURE_CACHE_HIT_RATE)
    return E_INVALIDARG;
  return DXGI_ERROR_UNSUPPORTED;
}

UINT STDMETHODCALLTYPE D3D10Device::GetCreationFlags() {
  return dev_->GetCreationFlags();
}

HRESULT STDMETHODCALLTYPE D3D10Device::OpenSharedResource(
    HANDLE hResource, REFIID ReturnedInterface, void **ppResource
) {
  if (ReturnedInterface == __uuidof(ID3D10Resource) || ReturnedInterface == __uuidof(ID3D10Buffer) ||
      ReturnedInterface == __uuidof(ID3D10Texture1D) || ReturnedInterface == __uuidof(ID3D10Texture2D) ||
      ReturnedInterface == __uuidof(ID3D10Texture3D)) {
    ComPtr<ID3D11Resource> res;
    HRESULT hr = dev_->OpenSharedResource(hResource, IID_PPV_ARGS(&res));
    if (FAILED(hr)) return hr;
    return wrap_resource(res.Get(), ReturnedInterface, ppResource);
  }
  return dev_->OpenSharedResource(hResource, ReturnedInterface, ppResource);
}

void STDMETHODCALLTYPE D3D10Device::SetTextFilterSize(UINT, UINT) {}

void STDMETHODCALLTYPE D3D10Device::GetTextFilterSize(UINT *pWidth, UINT *pHeight) {
  if (pWidth) *pWidth = 0;
  if (pHeight) *pHeight = 0;
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateShaderResourceView1(
    ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D10ShaderResourceView1 **ppSRView
) {
  init_return_ptr(ppSRView);
  auto res = unwrap_resource(pResource);
  if (!res) return E_INVALIDARG;
  ComPtr<ID3D11ShaderResourceView> obj;
  HRESULT hr = dev_->CreateShaderResourceView(
      res.Get(), reinterpret_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC *>(pDesc), ppSRView ? &obj : nullptr
  );
  if (hr != S_OK || !ppSRView) return hr;
  return wrap_object<D3D10SRV>(obj.Get(), ppSRView);
}

HRESULT STDMETHODCALLTYPE D3D10Device::CreateBlendState1(
    const D3D10_BLEND_DESC1 *pBlendStateDesc, ID3D10BlendState1 **ppBlendState
) {
  init_return_ptr(ppBlendState);
  if (!pBlendStateDesc) return E_INVALIDARG;
  ComPtr<ID3D11BlendState> obj;
  HRESULT hr = dev_->CreateBlendState(
      reinterpret_cast<const D3D11_BLEND_DESC *>(pBlendStateDesc), ppBlendState ? &obj : nullptr
  );
  if (hr != S_OK || !ppBlendState) return hr;
  return wrap_object<D3D10BlendState>(obj.Get(), ppBlendState);
}

D3D10_FEATURE_LEVEL1 STDMETHODCALLTYPE D3D10Device::GetFeatureLevel() {
  return D3D10_FEATURE_LEVEL1(fl_);
}

} // namespace obelisk::d3d10

using namespace obelisk::d3d10;

extern "C" HRESULT STDMETHODCALLTYPE D3D10CoreCreateDevice(
    IDXGIFactory *pFactory, IDXGIAdapter *pAdapter, UINT Flags, D3D_FEATURE_LEVEL FeatureLevel,
    ID3D10Device **ppDevice
) {
  (void)pFactory;
  if (!ppDevice) return E_INVALIDARG;
  *ppDevice = nullptr;

  if (FeatureLevel == 0)
    FeatureLevel = D3D_FEATURE_LEVEL_10_0;
  if (!pAdapter || FeatureLevel > D3D_FEATURE_LEVEL_10_1)
    return E_INVALIDARG;

  UINT d3d11_flags = Flags & (D3D10_CREATE_DEVICE_SINGLETHREADED | D3D10_CREATE_DEVICE_DEBUG |
                              D3D10_CREATE_DEVICE_SWITCH_TO_REF |
                              D3D10_CREATE_DEVICE_PREVENT_INTERNAL_THREADING_OPTIMIZATIONS |
                              D3D10_CREATE_DEVICE_BGRA_SUPPORT |
                              D3D10_CREATE_DEVICE_PREVENT_ALTERING_LAYER_SETTINGS_FROM_REGISTRY);
  if (Flags & D3D10_CREATE_DEVICE_DEBUGGABLE)
    d3d11_flags |= D3D11_CREATE_DEVICE_DEBUGGABLE;

  ComPtr<ID3D11Device> d11_dev;
  ComPtr<ID3D11DeviceContext> d11_ctx;
  D3D_FEATURE_LEVEL actual_fl = FeatureLevel;

  HRESULT hr = D3D11CreateDevice(
      pAdapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, d3d11_flags, &FeatureLevel, 1, D3D11_SDK_VERSION,
      &d11_dev, &actual_fl, &d11_ctx
  );
  if (FAILED(hr) || !d11_dev || !d11_ctx)
    return FAILED(hr) ? hr : E_FAIL;

  bool mt = !(Flags & D3D10_CREATE_DEVICE_SINGLETHREADED);
  ComPtr<ID3D10Multithread> d11_mt;
  if (SUCCEEDED(d11_dev->QueryInterface(IID_PPV_ARGS(&d11_mt))))
    d11_mt->SetMultithreadProtected(mt ? TRUE : FALSE);

  auto *dev10 = new (std::nothrow) D3D10Device(std::move(d11_dev), std::move(d11_ctx), actual_fl, mt);
  if (!dev10) return E_OUTOFMEMORY;

  *ppDevice = static_cast<ID3D10Device *>(dev10);
  return S_OK;
}

extern "C" HRESULT STDMETHODCALLTYPE D3D10CoreRegisterLayers() {
  return S_OK;
}

// Called by Neptune's dxgi.dll (gsc_GetBuffer) when a D3D10 app requests
// IID_ID3D10Texture2D or IID_ID3D10Resource on a DXGI swapchain backbuffer.
extern "C" HRESULT STDMETHODCALLTYPE ObeliskD3D10WrapResource(
    ID3D11Device *pDevice, ID3D11Resource *pResource, REFIID riid, void **ppvOut
) {
  if (!ppvOut) return E_POINTER;
  *ppvOut = nullptr;
  if (!pResource) return E_INVALIDARG;

  ComPtr<ID3D11Device> d11;
  if (pDevice) {
    d11 = pDevice;
  } else {
    pResource->GetDevice(&d11);
  }
  if (!d11) return E_NOINTERFACE;

  ComPtr<D3D10Device> dev10 = D3D10Device::find_for(d11.Get());
  if (!dev10) return E_NOINTERFACE;

  return dev10->wrap_resource(pResource, riid, ppvOut);
}

// Called by Neptune's dxgi.dll (gsc_GetDevice) when a D3D10 app calls
// IDXGISwapChain::GetDevice(IID_ID3D10Device / IID_ID3D10Device1).
extern "C" HRESULT STDMETHODCALLTYPE ObeliskD3D10WrapDevice(
    ID3D11Device *pDevice, REFIID riid, void **ppvOut
) {
  if (!ppvOut) return E_POINTER;
  *ppvOut = nullptr;
  if (!pDevice) return E_INVALIDARG;

  ComPtr<D3D10Device> dev10 = D3D10Device::find_for(pDevice);
  if (!dev10) return E_NOINTERFACE;

  return dev10->QueryInterface(riid, ppvOut);
}
