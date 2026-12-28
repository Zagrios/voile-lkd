// Standalone Direct3D 10 / 10.1 Core layered over public ID3D11Device / ID3D11DeviceContext.
// Adapted from Mullion / DXMT src/d3d10 (LGPL-2.1+).
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d10_1.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

namespace obelisk::d3d10 {

using Microsoft::WRL::ComPtr;

class D3D10Device;

inline UINT convert_d3d11_misc_flags(UINT flags) {
  UINT ret = 0;
  if (flags & D3D11_RESOURCE_MISC_GENERATE_MIPS) ret |= D3D10_RESOURCE_MISC_GENERATE_MIPS;
  if (flags & D3D11_RESOURCE_MISC_SHARED) ret |= D3D10_RESOURCE_MISC_SHARED;
  if (flags & D3D11_RESOURCE_MISC_TEXTURECUBE) ret |= D3D10_RESOURCE_MISC_TEXTURECUBE;
  if (flags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) ret |= D3D10_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  if (flags & D3D11_RESOURCE_MISC_GDI_COMPATIBLE) ret |= D3D10_RESOURCE_MISC_GDI_COMPATIBLE;
  return ret;
}

inline HRESULT convert_d3d10_misc_flags(UINT flags, UINT &ret) {
  if (flags & ~(D3D10_RESOURCE_MISC_GENERATE_MIPS | D3D10_RESOURCE_MISC_SHARED | D3D10_RESOURCE_MISC_TEXTURECUBE |
                D3D10_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D10_RESOURCE_MISC_GDI_COMPATIBLE))
    return E_INVALIDARG;
  ret = 0;
  if (flags & D3D10_RESOURCE_MISC_GENERATE_MIPS) ret |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
  if (flags & D3D10_RESOURCE_MISC_SHARED) ret |= D3D11_RESOURCE_MISC_SHARED;
  if (flags & D3D10_RESOURCE_MISC_TEXTURECUBE) ret |= D3D11_RESOURCE_MISC_TEXTURECUBE;
  if (flags & D3D10_RESOURCE_MISC_SHARED_KEYEDMUTEX) ret |= D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
  if (flags & D3D10_RESOURCE_MISC_GDI_COMPATIBLE) ret |= D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
  return S_OK;
}

// Base registry handle for non-owning lookup in D3D10Device's wrapper map.
struct WrapperBase {
  std::atomic<ULONG> ref_{1};
  D3D10Device *owner_ = nullptr;
  void *key_ = nullptr;

  virtual ~WrapperBase() = default;
  virtual HRESULT query_self(REFIID riid, void **out) = 0;

  bool try_add_ref() {
    ULONG cur = ref_.load(std::memory_order_relaxed);
    while (cur > 0) {
      if (ref_.compare_exchange_weak(cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed))
        return true;
    }
    return false;
  }
};

// Shared child base implementing COM lifetime + forwarding unknown IIDs to the wrapped D3D11 object.
template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface = void>
class D3D10Child : public D3D10Iface, public WrapperBase {
public:
  ComPtr<D3D11Iface> d3d11;

  D3D10Child(D3D10Device *owner, void *key, D3D11Iface *obj);
  ~D3D10Child() override;

  HRESULT query_self(REFIID riid, void **out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D10DeviceChild) || riid == __uuidof(D3D10Iface)) {
      *out = static_cast<D3D10Iface *>(this);
      AddRef();
      return S_OK;
    }
    if constexpr (!std::is_void_v<ExtraIface>) {
      if (riid == __uuidof(ExtraIface)) {
        *out = static_cast<ExtraIface *>(this);
        AddRef();
        return S_OK;
      }
    }
    return E_NOINTERFACE;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
    if (SUCCEEDED(query_self(riid, out)))
      return S_OK;
    return d3d11->QueryInterface(riid, out);
  }

  ULONG STDMETHODCALLTYPE AddRef() override {
    return ref_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = ref_.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (n == 0)
      delete this;
    return n;
  }

  void STDMETHODCALLTYPE GetDevice(ID3D10Device **ppDevice) override;

  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override {
    return d3d11->GetPrivateData(guid, pDataSize, pData);
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override {
    return d3d11->SetPrivateData(guid, DataSize, pData);
  }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override {
    return d3d11->SetPrivateDataInterface(guid, pData);
  }
};

template <typename D3D10Iface, typename D3D11Iface>
class D3D10Resource : public D3D10Child<D3D10Iface, D3D11Iface, ID3D10Resource> {
public:
  using Base = D3D10Child<D3D10Iface, D3D11Iface, ID3D10Resource>;
  ID3D11DeviceContext *ctx_;

  D3D10Resource(D3D10Device *owner, void *key, D3D11Iface *obj, ID3D11DeviceContext *ctx)
      : Base(owner, key, obj), ctx_(ctx) {}

  HRESULT query_self(REFIID riid, void **out) override {
    if (riid == __uuidof(ID3D11Resource)) {
      if (!out) return E_POINTER;
      *out = static_cast<ID3D11Resource *>(this->d3d11.Get());
      this->d3d11->AddRef();
      return S_OK;
    }
    return Base::query_self(riid, out);
  }

  void STDMETHODCALLTYPE GetType(D3D10_RESOURCE_DIMENSION *rType) override {
    this->d3d11->GetType(reinterpret_cast<D3D11_RESOURCE_DIMENSION *>(rType));
  }
  void STDMETHODCALLTYPE SetEvictionPriority(UINT EvictionPriority) override {
    this->d3d11->SetEvictionPriority(EvictionPriority);
  }
  UINT STDMETHODCALLTYPE GetEvictionPriority() override {
    return this->d3d11->GetEvictionPriority();
  }
};

class D3D10Buffer final : public D3D10Resource<ID3D10Buffer, ID3D11Buffer> {
public:
  using D3D10Resource::D3D10Resource;
  HRESULT STDMETHODCALLTYPE Map(D3D10_MAP MapType, UINT MapFlags, void **ppData) override {
    D3D11_MAPPED_SUBRESOURCE sub{};
    HRESULT hr = ctx_->Map(d3d11.Get(), 0, D3D11_MAP(MapType), MapFlags, &sub);
    if (hr == S_OK && ppData) *ppData = sub.pData;
    return hr;
  }
  void STDMETHODCALLTYPE Unmap() override { ctx_->Unmap(d3d11.Get(), 0); }
  void STDMETHODCALLTYPE GetDesc(D3D10_BUFFER_DESC *pDesc) override {
    D3D11_BUFFER_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->ByteWidth = d.ByteWidth;
    pDesc->Usage = D3D10_USAGE(d.Usage);
    pDesc->BindFlags = d.BindFlags;
    pDesc->CPUAccessFlags = d.CPUAccessFlags;
    pDesc->MiscFlags = convert_d3d11_misc_flags(d.MiscFlags);
  }
};

class D3D10Texture1D final : public D3D10Resource<ID3D10Texture1D, ID3D11Texture1D> {
public:
  using D3D10Resource::D3D10Resource;
  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, void **ppData) override {
    D3D11_MAPPED_SUBRESOURCE sub{};
    HRESULT hr = ctx_->Map(d3d11.Get(), Subresource, D3D11_MAP(MapType), MapFlags, &sub);
    if (hr == S_OK && ppData) *ppData = sub.pData;
    return hr;
  }
  void STDMETHODCALLTYPE Unmap(UINT Subresource) override { ctx_->Unmap(d3d11.Get(), Subresource); }
  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE1D_DESC *pDesc) override {
    D3D11_TEXTURE1D_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Width = d.Width;
    pDesc->MipLevels = d.MipLevels;
    pDesc->ArraySize = d.ArraySize;
    pDesc->Format = d.Format;
    pDesc->Usage = D3D10_USAGE(d.Usage);
    pDesc->BindFlags = d.BindFlags;
    pDesc->CPUAccessFlags = d.CPUAccessFlags;
    pDesc->MiscFlags = convert_d3d11_misc_flags(d.MiscFlags);
  }
};

class D3D10Texture2D final : public D3D10Resource<ID3D10Texture2D, ID3D11Texture2D> {
public:
  using D3D10Resource::D3D10Resource;
  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, D3D10_MAPPED_TEXTURE2D *pMapped) override {
    D3D11_MAPPED_SUBRESOURCE sub{};
    HRESULT hr = ctx_->Map(d3d11.Get(), Subresource, D3D11_MAP(MapType), MapFlags, &sub);
    if (hr == S_OK && pMapped) {
      pMapped->pData = sub.pData;
      pMapped->RowPitch = sub.RowPitch;
    }
    return hr;
  }
  void STDMETHODCALLTYPE Unmap(UINT Subresource) override { ctx_->Unmap(d3d11.Get(), Subresource); }
  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE2D_DESC *pDesc) override {
    D3D11_TEXTURE2D_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Width = d.Width;
    pDesc->Height = d.Height;
    pDesc->MipLevels = d.MipLevels;
    pDesc->ArraySize = d.ArraySize;
    pDesc->Format = d.Format;
    pDesc->SampleDesc = d.SampleDesc;
    pDesc->Usage = D3D10_USAGE(d.Usage);
    pDesc->BindFlags = d.BindFlags;
    pDesc->CPUAccessFlags = d.CPUAccessFlags;
    pDesc->MiscFlags = convert_d3d11_misc_flags(d.MiscFlags);
  }
};

class D3D10Texture3D final : public D3D10Resource<ID3D10Texture3D, ID3D11Texture3D> {
public:
  using D3D10Resource::D3D10Resource;
  HRESULT STDMETHODCALLTYPE Map(UINT Subresource, D3D10_MAP MapType, UINT MapFlags, D3D10_MAPPED_TEXTURE3D *pMapped) override {
    D3D11_MAPPED_SUBRESOURCE sub{};
    HRESULT hr = ctx_->Map(d3d11.Get(), Subresource, D3D11_MAP(MapType), MapFlags, &sub);
    if (hr == S_OK && pMapped) {
      pMapped->pData = sub.pData;
      pMapped->RowPitch = sub.RowPitch;
      pMapped->DepthPitch = sub.DepthPitch;
    }
    return hr;
  }
  void STDMETHODCALLTYPE Unmap(UINT Subresource) override { ctx_->Unmap(d3d11.Get(), Subresource); }
  void STDMETHODCALLTYPE GetDesc(D3D10_TEXTURE3D_DESC *pDesc) override {
    D3D11_TEXTURE3D_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Width = d.Width;
    pDesc->Height = d.Height;
    pDesc->Depth = d.Depth;
    pDesc->MipLevels = d.MipLevels;
    pDesc->Format = d.Format;
    pDesc->Usage = D3D10_USAGE(d.Usage);
    pDesc->BindFlags = d.BindFlags;
    pDesc->CPUAccessFlags = d.CPUAccessFlags;
    pDesc->MiscFlags = convert_d3d11_misc_flags(d.MiscFlags);
  }
};

template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface = void>
class D3D10View : public D3D10Child<D3D10Iface, D3D11Iface, ExtraIface> {
public:
  using D3D10Child<D3D10Iface, D3D11Iface, ExtraIface>::D3D10Child;
  void STDMETHODCALLTYPE GetResource(ID3D10Resource **ppResource) override;
};

class D3D10SRV final : public D3D10View<ID3D10ShaderResourceView1, ID3D11ShaderResourceView, ID3D10ShaderResourceView> {
public:
  using D3D10View::D3D10View;
  HRESULT query_self(REFIID riid, void **out) override {
    if (riid == __uuidof(ID3D10View)) {
      if (!out) return E_POINTER;
      *out = static_cast<ID3D10View *>(this);
      AddRef();
      return S_OK;
    }
    return D3D10View::query_self(riid, out);
  }
  void STDMETHODCALLTYPE GetDesc1(D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc) override {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d3d11->GetDesc(&d);
    memcpy(pDesc, &d, sizeof(*pDesc));
    if (d.ViewDimension > D3D11_SRV_DIMENSION_TEXTURECUBEARRAY)
      pDesc->ViewDimension = D3D10_1_SRV_DIMENSION_UNKNOWN;
  }
  void STDMETHODCALLTYPE GetDesc(D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc) override {
    D3D10_SHADER_RESOURCE_VIEW_DESC1 d{};
    GetDesc1(&d);
    memcpy(pDesc, &d, sizeof(*pDesc));
    if (d.ViewDimension == D3D10_1_SRV_DIMENSION_TEXTURECUBEARRAY)
      pDesc->ViewDimension = D3D10_SRV_DIMENSION_UNKNOWN;
  }
};

class D3D10RTV final : public D3D10View<ID3D10RenderTargetView, ID3D11RenderTargetView, ID3D10View> {
public:
  using D3D10View::D3D10View;
  void STDMETHODCALLTYPE GetDesc(D3D10_RENDER_TARGET_VIEW_DESC *pDesc) override {
    D3D11_RENDER_TARGET_VIEW_DESC d{};
    d3d11->GetDesc(&d);
    memcpy(pDesc, &d, sizeof(*pDesc));
  }
};

class D3D10DSV final : public D3D10View<ID3D10DepthStencilView, ID3D11DepthStencilView, ID3D10View> {
public:
  using D3D10View::D3D10View;
  void STDMETHODCALLTYPE GetDesc(D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc) override {
    constexpr size_t dims = sizeof(D3D10_DEPTH_STENCIL_VIEW_DESC) - offsetof(D3D10_DEPTH_STENCIL_VIEW_DESC, Texture1D);
    D3D11_DEPTH_STENCIL_VIEW_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Format = d.Format;
    pDesc->ViewDimension = D3D10_DSV_DIMENSION(d.ViewDimension);
    memcpy(&pDesc->Texture1D, &d.Texture1D, dims);
  }
};

class D3D10InputLayout final : public D3D10Child<ID3D10InputLayout, ID3D11InputLayout> {
public:
  using D3D10Child::D3D10Child;
};

class D3D10VertexShader final : public D3D10Child<ID3D10VertexShader, ID3D11VertexShader> {
public:
  using D3D10Child::D3D10Child;
};

class D3D10GeometryShader final : public D3D10Child<ID3D10GeometryShader, ID3D11GeometryShader> {
public:
  using D3D10Child::D3D10Child;
};

class D3D10PixelShader final : public D3D10Child<ID3D10PixelShader, ID3D11PixelShader> {
public:
  using D3D10Child::D3D10Child;
};

class D3D10BlendState final : public D3D10Child<ID3D10BlendState1, ID3D11BlendState, ID3D10BlendState> {
public:
  using D3D10Child::D3D10Child;
  void STDMETHODCALLTYPE GetDesc(D3D10_BLEND_DESC *pDesc) override {
    D3D11_BLEND_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->AlphaToCoverageEnable = d.AlphaToCoverageEnable;
    pDesc->SrcBlend = D3D10_BLEND(d.RenderTarget[0].SrcBlend);
    pDesc->DestBlend = D3D10_BLEND(d.RenderTarget[0].DestBlend);
    pDesc->BlendOp = D3D10_BLEND_OP(d.RenderTarget[0].BlendOp);
    pDesc->SrcBlendAlpha = D3D10_BLEND(d.RenderTarget[0].SrcBlendAlpha);
    pDesc->DestBlendAlpha = D3D10_BLEND(d.RenderTarget[0].DestBlendAlpha);
    pDesc->BlendOpAlpha = D3D10_BLEND_OP(d.RenderTarget[0].BlendOpAlpha);
    for (unsigned i = 0; i < 8; i++) {
      unsigned id = d.IndependentBlendEnable ? i : 0;
      pDesc->BlendEnable[i] = d.RenderTarget[id].BlendEnable;
      pDesc->RenderTargetWriteMask[i] = d.RenderTarget[id].RenderTargetWriteMask;
    }
  }
  void STDMETHODCALLTYPE GetDesc1(D3D10_BLEND_DESC1 *pDesc) override {
    d3d11->GetDesc(reinterpret_cast<D3D11_BLEND_DESC *>(pDesc));
  }
};

class D3D10DepthStencilState final : public D3D10Child<ID3D10DepthStencilState, ID3D11DepthStencilState> {
public:
  using D3D10Child::D3D10Child;
  void STDMETHODCALLTYPE GetDesc(D3D10_DEPTH_STENCIL_DESC *pDesc) override {
    d3d11->GetDesc(reinterpret_cast<D3D11_DEPTH_STENCIL_DESC *>(pDesc));
  }
};

class D3D10RasterizerState final : public D3D10Child<ID3D10RasterizerState, ID3D11RasterizerState> {
public:
  using D3D10Child::D3D10Child;
  void STDMETHODCALLTYPE GetDesc(D3D10_RASTERIZER_DESC *pDesc) override {
    d3d11->GetDesc(reinterpret_cast<D3D11_RASTERIZER_DESC *>(pDesc));
  }
};

class D3D10SamplerState final : public D3D10Child<ID3D10SamplerState, ID3D11SamplerState> {
public:
  using D3D10Child::D3D10Child;
  void STDMETHODCALLTYPE GetDesc(D3D10_SAMPLER_DESC *pDesc) override {
    D3D11_SAMPLER_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Filter = D3D10_FILTER(d.Filter);
    pDesc->AddressU = D3D10_TEXTURE_ADDRESS_MODE(d.AddressU);
    pDesc->AddressV = D3D10_TEXTURE_ADDRESS_MODE(d.AddressV);
    pDesc->AddressW = D3D10_TEXTURE_ADDRESS_MODE(d.AddressW);
    pDesc->MipLODBias = d.MipLODBias;
    pDesc->MaxAnisotropy = d.MaxAnisotropy;
    pDesc->ComparisonFunc = D3D10_COMPARISON_FUNC(d.ComparisonFunc);
    pDesc->MinLOD = d.MinLOD;
    pDesc->MaxLOD = d.MaxLOD;
    for (unsigned i = 0; i < 4; i++) pDesc->BorderColor[i] = d.BorderColor[i];
  }
};

class D3D10Query final : public D3D10Child<ID3D10Predicate, ID3D11Query, ID3D10Query> {
public:
  ID3D11DeviceContext *ctx_;
  D3D10Query(D3D10Device *owner, void *key, ID3D11Query *obj, ID3D11DeviceContext *ctx)
      : D3D10Child(owner, key, obj), ctx_(ctx) {}

  HRESULT query_self(REFIID riid, void **out) override {
    if (riid == __uuidof(ID3D10Asynchronous)) {
      if (!out) return E_POINTER;
      *out = static_cast<ID3D10Asynchronous *>(this);
      AddRef();
      return S_OK;
    }
    return D3D10Child::query_self(riid, out);
  }
  void STDMETHODCALLTYPE Begin() override { ctx_->Begin(d3d11.Get()); }
  void STDMETHODCALLTYPE End() override { ctx_->End(d3d11.Get()); }
  bool is_stats() const {
    D3D11_QUERY_DESC d{};
    d3d11->GetDesc(&d);
    return d.Query == D3D11_QUERY_PIPELINE_STATISTICS;
  }
  HRESULT STDMETHODCALLTYPE GetData(void *pData, UINT DataSize, UINT GetDataFlags) override {
    if (!is_stats() || !DataSize)
      return ctx_->GetData(d3d11.Get(), pData, DataSize, GetDataFlags);
    if (DataSize != GetDataSize() || !pData)
      return E_INVALIDARG;
    D3D11_QUERY_DATA_PIPELINE_STATISTICS data{};
    HRESULT hr = ctx_->GetData(d3d11.Get(), &data, sizeof(data), GetDataFlags);
    if (hr == S_OK) memcpy(pData, &data, DataSize);
    return hr;
  }
  UINT STDMETHODCALLTYPE GetDataSize() override {
    return is_stats() ? sizeof(D3D10_QUERY_DATA_PIPELINE_STATISTICS) : d3d11->GetDataSize();
  }
  void STDMETHODCALLTYPE GetDesc(D3D10_QUERY_DESC *pDesc) override {
    D3D11_QUERY_DESC d{};
    d3d11->GetDesc(&d);
    pDesc->Query = D3D10_QUERY(d.Query);
    pDesc->MiscFlags = d.MiscFlags;
  }
};

class D3D10Device final : public ID3D10Device1, public ID3D10Multithread {
public:
  D3D10Device(ComPtr<ID3D11Device> dev, ComPtr<ID3D11DeviceContext> ctx, D3D_FEATURE_LEVEL fl, bool mt_protected);
  ~D3D10Device();

  static ComPtr<D3D10Device> find_for(ID3D11Device *d11);

  bool try_add_ref() {
    ULONG cur = ref_.load(std::memory_order_relaxed);
    while (cur > 0) {
      if (ref_.compare_exchange_weak(cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  void register_wrapper(void *key, WrapperBase *w);
  void unregister_wrapper(void *key, WrapperBase *w);

  template <typename Wrapper, typename D3D11Iface, typename D3D10Out, typename... Args>
  HRESULT wrap_object(D3D11Iface *obj, D3D10Out **out, Args &&...args) {
    if (!out) return S_OK;
    *out = nullptr;
    if (!obj) return S_OK;
    ComPtr<IUnknown> unk;
    obj->QueryInterface(IID_PPV_ARGS(&unk));
    void *key = unk.Get();
    {
      std::lock_guard<std::mutex> lk(map_mtx_);
      auto it = wrappers_.find(key);
      if (it != wrappers_.end() && it->second->try_add_ref()) {
        HRESULT hr = it->second->query_self(__uuidof(D3D10Out), reinterpret_cast<void **>(out));
        static_cast<Wrapper *>(it->second)->Release();
        return hr;
      }
    }
    auto *w = new (std::nothrow) Wrapper(this, key, obj, std::forward<Args>(args)...);
    if (!w) return E_OUTOFMEMORY;
    *out = static_cast<D3D10Out *>(w);
    return S_OK;
  }

  HRESULT wrap_resource(ID3D11Resource *res, REFIID riid, void **out);

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override;
  ULONG STDMETHODCALLTYPE AddRef() override;
  ULONG STDMETHODCALLTYPE Release() override;

  // ID3D10Multithread
  void STDMETHODCALLTYPE Enter() override;
  void STDMETHODCALLTYPE Leave() override;
  WINBOOL STDMETHODCALLTYPE SetMultithreadProtected(WINBOOL bMTProtect) override;
  WINBOOL STDMETHODCALLTYPE GetMultithreadProtected() override;

  // ID3D10Device / ID3D10Device1
#define D3D10_STAGE_DECL(P, Kind) \
  void STDMETHODCALLTYPE P##SetConstantBuffers(UINT, UINT, ID3D10Buffer *const *) override; \
  void STDMETHODCALLTYPE P##SetShaderResources(UINT, UINT, ID3D10ShaderResourceView *const *) override; \
  void STDMETHODCALLTYPE P##SetSamplers(UINT, UINT, ID3D10SamplerState *const *) override; \
  void STDMETHODCALLTYPE P##SetShader(ID3D10##Kind##Shader *) override; \
  void STDMETHODCALLTYPE P##GetConstantBuffers(UINT, UINT, ID3D10Buffer **) override; \
  void STDMETHODCALLTYPE P##GetShaderResources(UINT, UINT, ID3D10ShaderResourceView **) override; \
  void STDMETHODCALLTYPE P##GetSamplers(UINT, UINT, ID3D10SamplerState **) override; \
  void STDMETHODCALLTYPE P##GetShader(ID3D10##Kind##Shader **) override;
  D3D10_STAGE_DECL(VS, Vertex)
  D3D10_STAGE_DECL(PS, Pixel)
  D3D10_STAGE_DECL(GS, Geometry)
#undef D3D10_STAGE_DECL

  void STDMETHODCALLTYPE DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation) override;
  void STDMETHODCALLTYPE Draw(UINT VertexCount, UINT StartVertexLocation) override;
  void STDMETHODCALLTYPE IASetInputLayout(ID3D10InputLayout *pInputLayout) override;
  void STDMETHODCALLTYPE IASetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D10Buffer *const *ppVertexBuffers, const UINT *pStrides, const UINT *pOffsets) override;
  void STDMETHODCALLTYPE IASetIndexBuffer(ID3D10Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset) override;
  void STDMETHODCALLTYPE DrawIndexedInstanced(UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation) override;
  void STDMETHODCALLTYPE DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) override;
  void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY Topology) override;
  void STDMETHODCALLTYPE SetPredication(ID3D10Predicate *pPredicate, WINBOOL PredicateValue) override;
  void STDMETHODCALLTYPE OMSetRenderTargets(UINT NumViews, ID3D10RenderTargetView *const *ppRenderTargetViews, ID3D10DepthStencilView *pDepthStencilView) override;
  void STDMETHODCALLTYPE OMSetBlendState(ID3D10BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask) override;
  void STDMETHODCALLTYPE OMSetDepthStencilState(ID3D10DepthStencilState *pDepthStencilState, UINT StencilRef) override;
  void STDMETHODCALLTYPE SOSetTargets(UINT NumBuffers, ID3D10Buffer *const *ppSOTargets, const UINT *pOffsets) override;
  void STDMETHODCALLTYPE DrawAuto() override;
  void STDMETHODCALLTYPE RSSetState(ID3D10RasterizerState *pRasterizerState) override;
  void STDMETHODCALLTYPE RSSetViewports(UINT NumViewports, const D3D10_VIEWPORT *pViewports) override;
  void STDMETHODCALLTYPE RSSetScissorRects(UINT NumRects, const D3D10_RECT *pRects) override;
  void STDMETHODCALLTYPE CopySubresourceRegion(ID3D10Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, ID3D10Resource *pSrcResource, UINT SrcSubresource, const D3D10_BOX *pSrcBox) override;
  void STDMETHODCALLTYPE CopyResource(ID3D10Resource *pDstResource, ID3D10Resource *pSrcResource) override;
  void STDMETHODCALLTYPE UpdateSubresource(ID3D10Resource *pDstResource, UINT DstSubresource, const D3D10_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcDepthPitch) override;
  void STDMETHODCALLTYPE ClearRenderTargetView(ID3D10RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4]) override;
  void STDMETHODCALLTYPE ClearDepthStencilView(ID3D10DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil) override;
  void STDMETHODCALLTYPE GenerateMips(ID3D10ShaderResourceView *pShaderResourceView) override;
  void STDMETHODCALLTYPE ResolveSubresource(ID3D10Resource *pDstResource, UINT DstSubresource, ID3D10Resource *pSrcResource, UINT SrcSubresource, DXGI_FORMAT Format) override;
  void STDMETHODCALLTYPE IAGetInputLayout(ID3D10InputLayout **ppInputLayout) override;
  void STDMETHODCALLTYPE IAGetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D10Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets) override;
  void STDMETHODCALLTYPE IAGetIndexBuffer(ID3D10Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset) override;
  void STDMETHODCALLTYPE IAGetPrimitiveTopology(D3D10_PRIMITIVE_TOPOLOGY *pTopology) override;
  void STDMETHODCALLTYPE GetPredication(ID3D10Predicate **ppPredicate, WINBOOL *pPredicateValue) override;
  void STDMETHODCALLTYPE OMGetRenderTargets(UINT NumViews, ID3D10RenderTargetView **ppRenderTargetViews, ID3D10DepthStencilView **ppDepthStencilView) override;
  void STDMETHODCALLTYPE OMGetBlendState(ID3D10BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask) override;
  void STDMETHODCALLTYPE OMGetDepthStencilState(ID3D10DepthStencilState **ppDepthStencilState, UINT *pStencilRef) override;
  void STDMETHODCALLTYPE SOGetTargets(UINT NumBuffers, ID3D10Buffer **ppSOTargets, UINT *pOffsets) override;
  void STDMETHODCALLTYPE RSGetState(ID3D10RasterizerState **ppRasterizerState) override;
  void STDMETHODCALLTYPE RSGetViewports(UINT *NumViewports, D3D10_VIEWPORT *pViewports) override;
  void STDMETHODCALLTYPE RSGetScissorRects(UINT *NumRects, D3D10_RECT *pRects) override;
  HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override;
  HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT RaiseFlags) override;
  UINT STDMETHODCALLTYPE GetExceptionMode() override;
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override;
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override;
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override;
  void STDMETHODCALLTYPE ClearState() override;
  void STDMETHODCALLTYPE Flush() override;
  HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D10_BUFFER_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Buffer **ppBuffer) override;
  HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D10_TEXTURE1D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture1D **ppTexture1D) override;
  HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D10_TEXTURE2D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture2D **ppTexture2D) override;
  HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D10_TEXTURE3D_DESC *pDesc, const D3D10_SUBRESOURCE_DATA *pInitialData, ID3D10Texture3D **ppTexture3D) override;
  HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D10ShaderResourceView **ppSRView) override;
  HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D10Resource *pResource, const D3D10_RENDER_TARGET_VIEW_DESC *pDesc, ID3D10RenderTargetView **ppRTView) override;
  HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D10Resource *pResource, const D3D10_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D10DepthStencilView **ppDepthStencilView) override;
  HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D10_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D10InputLayout **ppInputLayout) override;
  HRESULT STDMETHODCALLTYPE CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10VertexShader **ppVertexShader) override;
  HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10GeometryShader **ppGeometryShader) override;
  HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void *pShaderBytecode, SIZE_T BytecodeLength, const D3D10_SO_DECLARATION_ENTRY *pSODeclaration, UINT NumEntries, UINT OutputStreamStride, ID3D10GeometryShader **ppGeometryShader) override;
  HRESULT STDMETHODCALLTYPE CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D10PixelShader **ppPixelShader) override;
  HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D10_BLEND_DESC *pBlendStateDesc, ID3D10BlendState **ppBlendState) override;
  HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D10_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D10DepthStencilState **ppDepthStencilState) override;
  HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D10_RASTERIZER_DESC *pRasterizerDesc, ID3D10RasterizerState **ppRasterizerState) override;
  HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D10_SAMPLER_DESC *pSamplerDesc, ID3D10SamplerState **ppSamplerState) override;
  HRESULT STDMETHODCALLTYPE CreateQuery(const D3D10_QUERY_DESC *pQueryDesc, ID3D10Query **ppQuery) override;
  HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D10_QUERY_DESC *pPredicateDesc, ID3D10Predicate **ppPredicate) override;
  HRESULT STDMETHODCALLTYPE CreateCounter(const D3D10_COUNTER_DESC *pCounterDesc, ID3D10Counter **ppCounter) override;
  HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport) override;
  HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels) override;
  void STDMETHODCALLTYPE CheckCounterInfo(D3D10_COUNTER_INFO *pCounterInfo) override;
  HRESULT STDMETHODCALLTYPE CheckCounter(const D3D10_COUNTER_DESC *pDesc, D3D10_COUNTER_TYPE *pType, UINT *pActiveCounters, char *name, UINT *pNameLength, char *units, UINT *pUnitsLength, char *description, UINT *pDescriptionLength) override;
  UINT STDMETHODCALLTYPE GetCreationFlags() override;
  HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE hResource, REFIID ReturnedInterface, void **ppResource) override;
  void STDMETHODCALLTYPE SetTextFilterSize(UINT Width, UINT Height) override;
  void STDMETHODCALLTYPE GetTextFilterSize(UINT *pWidth, UINT *pHeight) override;
  HRESULT STDMETHODCALLTYPE CreateShaderResourceView1(ID3D10Resource *pResource, const D3D10_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D10ShaderResourceView1 **ppSRView) override;
  HRESULT STDMETHODCALLTYPE CreateBlendState1(const D3D10_BLEND_DESC1 *pBlendStateDesc, ID3D10BlendState1 **ppBlendState) override;
  D3D10_FEATURE_LEVEL1 STDMETHODCALLTYPE GetFeatureLevel() override;

  ComPtr<ID3D11Device> dev_;
  ComPtr<ID3D11DeviceContext> ctx_;

private:
  std::atomic<ULONG> ref_{1};
  void *dev_key_ = nullptr;
  D3D_FEATURE_LEVEL fl_;
  CRITICAL_SECTION mt_cs_{};
  std::atomic<bool> mt_protected_{true};
  std::mutex map_mtx_;
  std::unordered_map<void *, WrapperBase *> wrappers_;
  UINT so_offsets_[4]{};
};

template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface>
D3D10Child<D3D10Iface, D3D11Iface, ExtraIface>::D3D10Child(D3D10Device *owner, void *key, D3D11Iface *obj)
    : d3d11(obj) {
  owner_ = owner;
  key_ = key;
  owner_->AddRef();
  owner_->register_wrapper(key_, this);
}

template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface>
D3D10Child<D3D10Iface, D3D11Iface, ExtraIface>::~D3D10Child() {
  owner_->unregister_wrapper(key_, this);
  d3d11.Reset();
  owner_->Release();
}

template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface>
void STDMETHODCALLTYPE D3D10Child<D3D10Iface, D3D11Iface, ExtraIface>::GetDevice(ID3D10Device **ppDevice) {
  if (!ppDevice) return;
  *ppDevice = static_cast<ID3D10Device *>(owner_);
  owner_->AddRef();
}

template <typename D3D10Iface, typename D3D11Iface, typename ExtraIface>
void STDMETHODCALLTYPE D3D10View<D3D10Iface, D3D11Iface, ExtraIface>::GetResource(ID3D10Resource **ppResource) {
  if (!ppResource) return;
  *ppResource = nullptr;
  ComPtr<ID3D11Resource> res;
  this->d3d11->GetResource(&res);
  if (res)
    this->owner_->wrap_resource(res.Get(), __uuidof(ID3D10Resource), reinterpret_cast<void **>(ppResource));
}

} // namespace obelisk::d3d10
