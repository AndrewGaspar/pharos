#pragma once
#include <d3d11.h>
#include <cstdint>
#include <memory>

namespace aco::gi_freshness {
class Session;
class Exposure {
public:
    Exposure() = default;
    Exposure(Exposure&&) noexcept;
    Exposure& operator=(Exposure&&) noexcept;
    Exposure(const Exposure&) = delete;
    Exposure& operator=(const Exposure&) = delete;
    ~Exposure();
    void close();
    explicit operator bool() const { return generation != 0; }
private:
    friend class Session;
    Exposure(std::shared_ptr<Session>,uint64_t);
    std::shared_ptr<Session> session;
    uint64_t generation{};
};

// Create, expose, abort and retire on the immediate-context/render thread. Each native frame
// gets a nonzero serial that never repeats in the session. A deferred producer retains the
// serial of the source bindings it was recorded with, independently of later optical replay.
class Session : public std::enable_shared_from_this<Session> {
public:
    static std::shared_ptr<Session> create(ID3D11DeviceContext* immediate);
    ~Session();
    Exposure expose(uint64_t tick,uint64_t frame_serial,uint32_t lens,bool selected);
    void abort();
    void retire();
    // These two calls may be recorded on a deferred context. Invalidate before *any*
    // private writes. Publish after the authenticated native dispatch, current (reset)
    // stencil count, mask and all candidate resources. The byte offset is uint aligned.
    void invalidate(ID3D11DeviceContext* recording) const;
    bool publish(ID3D11DeviceContext* recording,uint64_t recorded_frame_serial,
                 ID3D11Buffer* verified_stencils,UINT byte_offset) const;
    ID3D11Buffer* request() const; // read-only CB: generation/tick lo-hi; source serial lo-hi, lens, active
    ID3D11Buffer* lookup_gate() const; // borrowed. b13.x == 1 only on eligible execution
    Session(const Session&)=delete;
    Session& operator=(const Session&)=delete;
private:
    friend class Exposure;
    struct State;
    explicit Session(std::unique_ptr<State>);
    void close(uint64_t generation);
    std::unique_ptr<State> s;
};
}
