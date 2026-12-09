#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <map>
#include <memory>

namespace anvil11::stereo::lifetime {

// The game's object owns this note. The note must never retain the object it is attached to.
template <class T> struct ObjectNote final : IUnknown {
  T value;
  std::atomic<ULONG> refs{1};

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(IUnknown)) return E_NOINTERFACE;
    *out = this;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    const auto n = --refs;
    if (!n) delete this;
    return n;
  }
};

template <class T> Microsoft::WRL::ComPtr<ObjectNote<T>> find(ID3D11DeviceChild* owner, const GUID& key) {
  IUnknown* stored = nullptr;
  UINT size = sizeof(stored);
  Microsoft::WRL::ComPtr<ObjectNote<T>> note;
  if (owner && SUCCEEDED(owner->GetPrivateData(key, &size, &stored)) && size == sizeof(stored))
    note.Attach(static_cast<ObjectNote<T>*>(stored));
  return note;
}

template <class T> Microsoft::WRL::ComPtr<ObjectNote<T>> attach(ID3D11DeviceChild* owner, const GUID& key) {
  Microsoft::WRL::ComPtr<ObjectNote<T>> note;
  note.Attach(new ObjectNote<T>);
  if (FAILED(owner->SetPrivateDataInterface(key, note.Get()))) note.Reset();
  return note;
}

// Keyed by interface pointer for lookup, with an independent lifetime check on every reuse.
using Identity = std::shared_ptr<const char>;
inline Identity identify(ID3D11DeviceChild* owner, const GUID& key) {
  auto note = find<Identity>(owner, key);
  if (!note) {
    note = attach<Identity>(owner, key);
    if (note) note->value = std::make_shared<const char>(0);
  }
  return note ? note->value : Identity{};
}

template <class T> class CameraCopies {
 public:
  bool has_room(size_t limit) {
    if (copies_.size() >= limit) prune();
    return copies_.size() < limit;
  }
  void insert(ID3D11Buffer* buffer, const std::shared_ptr<T>& copy) { copies_[buffer] = copy; }
  std::shared_ptr<T> find(ID3D11Buffer* buffer) const {
    auto it = copies_.find(buffer);
    return it == copies_.end() ? nullptr : it->second.lock();
  }
  void prune() { std::erase_if(copies_, [](const auto& entry) { return entry.second.expired(); }); }
  bool empty() const { return copies_.empty(); }
  size_t size() const { return copies_.size(); }
  template <class Do> void for_each_live(Do action) const {
    for (const auto& [_, copy] : copies_)
      if (auto binding = copy.lock()) action(*binding);
  }

 private:
  std::map<ID3D11Buffer*, std::weak_ptr<T>> copies_;
};

}  // namespace anvil11::stereo::lifetime
