#include "d3d9_device.hpp"

namespace mullion::d3d9 {

HRESULT
Adapter9::configure(std::span<const D3D9ON12_ARGS> overrides) {
  (void)overrides;
  return S_OK;
}

static constexpr UINT layer_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

HRESULT
Adapter9::native(ID3D11Device **device, D3D_FEATURE_LEVEL *feature) const {
  return D3D11CreateDevice(dxgi.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, layer_flags, nullptr, 0,
                           D3D11_SDK_VERSION, device, feature, nullptr);
}

HRESULT
Adapter9::create(ID3D11Device **device) const {
  return native(device, nullptr);
}

HRESULT
MTLD3D9Device::query_on12(void **out) {
  (void)out;
  return E_NOINTERFACE;
}

} // namespace mullion::d3d9
