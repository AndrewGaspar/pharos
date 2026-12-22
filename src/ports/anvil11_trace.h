#pragma once
#include <d3d11.h>

#include <cstdint>
#include <string>

// The ports' frame recorder (Syndicate and Unity research). Writes the same events.jsonl schema as Pharos's
// trace/trace.cpp, so tools/capsum.py and tools/passes.py read its captures.
//
// Arm it with `quiver lab call <i> capture [frames]` or by creating <out>\capture (its content, if
// any, is the frame count). The next frames go to <out>\cap-<n>\events.jsonl, with every shader they
// use in cap-<n>\shaders\<hash>.<vs|ps|cs>.dxbc (and .asm when the prefix's d3dcompiler can
// disassemble). Constant-buffer contents ("vscbd"/"pscbd"/"cscbd") are written once per (stage,
// shader, buffer, contents) for: full-screen draws (Draw with at most 6 vertices), every dispatch,
// shaders listed by hash prefix in <out>\cbwatch.txt, and every draw with `capture N all`.
namespace anvil11::trace {
void configure(bool save_bytecode);
// Observe shader roles and deferred contexts before a swapchain owner is known.
void observe_device(ID3D11Device* device);
// Bind the recorder and stereo replay to the game swapchain's immediate context.
void install(ID3D11Device* device);
// From the swapchain's Present.
void on_present();
// Arms a capture of `frames` frames; `all_cbs` dumps constant buffers for every draw.
std::string arm(int frames, bool all_cbs);
// Writes the created shaders of a kind (vs, ps, cs) whose hash starts with `prefix`, used or not.
std::string shaders(const std::string& kind, const std::string& prefix);
// Shader hash (the first 8 bytes of the DXBC checksum) of a shader created through the hooks; 0 if unknown.
uint64_t shader_hash(ID3D11DeviceChild* shader);
std::string hex64(uint64_t v);
}  // namespace anvil11::trace
