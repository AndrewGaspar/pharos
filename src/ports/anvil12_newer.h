#pragma once
#include <d3d12.h>

// Interfaces newer than MinGW's d3d12.h, declared from Microsoft's DirectX-Headers (MIT) with only the
// methods in vtable order that the probe hooks. The descriptions they take stay opaque.
namespace anvil12 {
MIDL_INTERFACE("ee936ef9-599d-4d28-938e-23c4ad05ce51") List8 : ID3D12GraphicsCommandList7 {
  virtual void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT front, UINT back) = 0;
};
MIDL_INTERFACE("34ed2808-ffe6-4c2b-b11a-cabd2b0c59e1") List9 : List8 {
  virtual void STDMETHODCALLTYPE RSSetDepthBias(FLOAT bias, FLOAT clamp, FLOAT slope) = 0;
  virtual void STDMETHODCALLTYPE IASetIndexBufferStripCutValue(D3D12_INDEX_BUFFER_STRIP_CUT_VALUE value) = 0;
};
MIDL_INTERFACE("7013c015-d161-4b63-a08c-238552dd8acc") List10 : List9 {
  virtual void STDMETHODCALLTYPE SetProgram(const void* desc) = 0;
  virtual void STDMETHODCALLTYPE DispatchGraph(const void* desc) = 0;
};
MIDL_INTERFACE("5405c344-d457-444e-b4dd-2366e45aee39") Device11 : ID3D12Device10 {
  virtual void STDMETHODCALLTYPE CreateSampler2(const void* desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) = 0;
};
}  // namespace anvil12
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL(anvil12::List8, 0xee936ef9, 0x599d, 0x4d28, 0x93, 0x8e, 0x23, 0xc4, 0xad, 0x05, 0xce, 0x51)
__CRT_UUID_DECL(anvil12::List9, 0x34ed2808, 0xffe6, 0x4c2b, 0xb1, 0x1a, 0xca, 0xbd, 0x2b, 0x0c, 0x59, 0xe1)
__CRT_UUID_DECL(anvil12::List10, 0x7013c015, 0xd161, 0x4b63, 0xa0, 0x8c, 0x23, 0x85, 0x52, 0xdd, 0x8a, 0xcc)
__CRT_UUID_DECL(anvil12::Device11, 0x5405c344, 0xd457, 0x444e, 0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39)
#endif
