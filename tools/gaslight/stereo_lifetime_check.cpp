// Cross-compile with x86_64-w64-mingw32-g++ -std=c++20 -static -Isrc and run under Wine.
// The fake DeviceChild implements the COM private-data reference contract without a GPU.
#include "ports/anvil11_stereo_lifetime.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <optional>
#include <vector>

using namespace anvil11::stereo::lifetime;

namespace {
constexpr GUID kTestKey{0x18ecc960, 0xe8ca, 0x4224, {0xa8, 0x6c, 0xeb, 0x58, 0x1c, 0xf2, 0xa7, 0x85}};

struct Child final : ID3D11DeviceChild {
  IUnknown* note = nullptr;
  bool reject = false;
  ~Child() { if (note) note->Release(); }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
    *out = nullptr;
    if (id != __uuidof(IUnknown) && id != __uuidof(ID3D11DeviceChild)) return E_NOINTERFACE;
    *out = this;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  void STDMETHODCALLTYPE GetDevice(ID3D11Device** out) override { *out = nullptr; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID key, UINT* size, void* out) override {
    if (key != kTestKey || !note) return DXGI_ERROR_NOT_FOUND;
    if (*size < sizeof(note)) return DXGI_ERROR_MORE_DATA;
    *size = sizeof(note);
    if (out) {
      note->AddRef();
      *static_cast<IUnknown**>(out) = note;
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID key, const IUnknown* value) override {
    if (reject || key != kTestKey) return E_FAIL;
    auto* next = const_cast<IUnknown*>(value);
    if (next) next->AddRef();
    if (note) note->Release();
    note = next;
    return S_OK;
  }
  ULONG refs = 1;
};

struct Binding {
  unsigned native = 0, value = 0;
};
using TaggedBindings = std::vector<std::shared_ptr<Binding>>;
}  // namespace

int main() {
  std::optional<Child> resource(std::in_place);
  const auto original_address = &*resource;
  std::weak_ptr<const char> original = identify(&*resource, kTestKey);
  assert(!original.expired() && original.lock() == identify(&*resource, kTestKey));
  resource.reset();
  assert(original.expired());
  resource.emplace();
  assert(original_address == &*resource && original.expired() && identify(&*resource, kTestKey));

  Child reject;
  reject.reject = true;
  assert(!attach<TaggedBindings>(&reject, kTestKey) && !find<TaggedBindings>(&reject, kTestKey));

  // Reuse released COM object addresses and buffer-key addresses over 600,000 submissions.
  CameraCopies<Binding> copies;
  std::array<char, 33> keys{};
  auto key = [&](size_t i) { return reinterpret_cast<ID3D11Buffer*>(&keys[i]); };
  std::optional<Child> persistent(std::in_place);
  {
    auto copy = std::make_shared<Binding>(Binding{13, 99});
    copies.insert(key(0), copy);
    auto note = attach<TaggedBindings>(&*persistent, kTestKey);
    assert(note && persistent->refs == 1);
    note->value.push_back(copy);
  }
  std::optional<Child> list;
  constexpr unsigned kFrames = 20000;
  for (unsigned frame = 1; frame <= kFrames; ++frame) {
    for (unsigned submission = 1; submission <= 30; ++submission) {
      list.emplace();
      assert(!find<TaggedBindings>(&*list, kTestKey) && !copies.find(key(submission)));
      auto copy = std::make_shared<Binding>(Binding{frame, frame + 1});
      assert(copies.has_room(4096));
      copies.insert(key(submission), copy);
      auto note = attach<TaggedBindings>(&*list, kTestKey);
      assert(note);
      note->value.push_back(copy);
      assert(find<TaggedBindings>(&*list, kTestKey)->value.front()->native == frame);
      assert(list->refs == 1);
      list.reset();
    }
    copies.prune();
    assert(copies.size() == 1 && copies.find(key(0))->value == 99);
  }
  auto receipt = find<TaggedBindings>(&*persistent, kTestKey);
  copies.for_each_live([](Binding& copy) { copy.value = copy.native; });
  assert(receipt->value.front()->value == 13);
  receipt.Reset();
  persistent.reset();
  copies.prune();
  assert(copies.empty());

  std::vector<std::shared_ptr<Binding>> live(4096);
  std::vector<char> capacity_keys(live.size());
  for (size_t i = 0; i < live.size(); ++i) {
    assert(copies.has_room(live.size()));
    live[i] = std::make_shared<Binding>();
    copies.insert(reinterpret_cast<ID3D11Buffer*>(&capacity_keys[i]), live[i]);
  }
  assert(!copies.has_room(live.size()));
  live.front().reset();
  assert(copies.has_room(live.size()) && copies.size() == live.size() - 1);
  std::puts("600000 command-list notes retired; persistent restore, address reuse and live capacity passed");
}
