#pragma once
// The game's buffer binds and attribute pointers without the ones that change nothing (gl_binds.cpp): the pure part,
// separate for gl_binds_test.
//
// Every mesh draw of the game binds its vertex and index buffer, points its attributes, draws, and unbinds both buffers;
// the next draw binds its own two at once. Here an unbind waits: it is dropped when another bind of that kind follows,
// and done before anything that would notice (an attribute pointer, an indexed draw, the end of the run). A bind or an
// attribute pointer that is exactly the one in force is left out.
//
// What is known holds for one run: from one glUseProgram to the next. The game changes the program between its passes and
// before and after its other drawing, and so does everything else that draws; at the end of a run the waiting unbinds are
// done and everything known is forgotten. A buffer deleted anywhere (its name can come back as another buffer) makes it
// forget too.
#include <cstdint>

namespace gl_binds {

inline constexpr uint32_t kArray = 0x8892, kElement = 0x8893; // GL_ARRAY_BUFFER, GL_ELEMENT_ARRAY_BUFFER
inline constexpr uint32_t kAttributes = 16;
inline constexpr uint32_t kUnknown = ~0u;

struct Counts {
    uint64_t binds = 0, binds_left_out = 0, unbinds = 0, unbinds_done = 0, pointers = 0, pointers_left_out = 0, draws = 0, runs = 0;
};

struct Pointer {
    uint32_t buffer = kUnknown;
    int32_t size = 0;
    uint32_t type = 0;
    int32_t stride = 0;
    const void* offset = nullptr;
    uint8_t normalized = 0;
    bool operator==(const Pointer&) const = default;
};

// Gl: bind(target, buffer), pointer(index, size, type, normalized, stride, offset)
template <class Gl> class Run {
public:
    explicit Run(Gl gl) : gl_(gl) {}
    Counts n;

    // `deleted`: a number that changes whenever a buffer is deleted
    void bind(uint32_t target, uint32_t buffer, uint32_t deleted)
    {
        const uint32_t k = target - kArray;
        if (k > 1) return gl_.bind(target, buffer);
        if (!buffer) {
            ++n.unbinds;
            waiting_ |= 1u << k;
            return;
        }
        ++n.binds;
        if (deleted != deleted_) forget(), deleted_ = deleted;
        waiting_ &= ~(1u << k);
        if (bound_[k] == buffer) {
            ++n.binds_left_out;
            return;
        }
        bound_[k] = buffer;
        gl_.bind(target, buffer);
    }

    void pointer(uint32_t index, int32_t size, uint32_t type, uint8_t normalized, int32_t stride, const void* offset, uint32_t deleted)
    {
        ++n.pointers;
        if (waiting_ & 1) unbind(0); // points into the game's own memory
        if (deleted != deleted_) forget(), deleted_ = deleted;
        const Pointer p{bound_[0], size, type, stride, offset, normalized};
        if (index < kAttributes) {
            if (p.buffer && p.buffer != kUnknown && at_[index] == p) {
                ++n.pointers_left_out;
                return;
            }
            at_[index] = p;
        }
        gl_.pointer(index, size, type, normalized, stride, offset);
    }

    void before_indexed_draw()
    {
        ++n.draws;
        if (waiting_ & 2) unbind(1);
    }

    // glUseProgram, the end of a frame, and before anything draws that doesn't come through here
    void end()
    {
        ++n.runs;
        if (waiting_ & 1) unbind(0);
        if (waiting_ & 2) unbind(1);
        forget();
    }

    // somebody else may have bound something
    void forget()
    {
        bound_[0] = bound_[1] = kUnknown;
        for (Pointer& p : at_) p.buffer = kUnknown;
    }

    // Is what is known true? look.bound(k) and look.attribute(i) say what the driver has. 0: yes; 1, 2: the vertex or index buffer isn't
    // the one thought; 3 + i: attribute i isn't.
    template <class Look> int wrong(const Look& look, uint32_t deleted) const
    {
        if (deleted != deleted_) return 0; // forgotten before anything is left out again
        for (int k = 0; k < 2; ++k)
            if (bound_[k] != kUnknown && look.bound(k) != bound_[k]) return 1 + k;
        for (uint32_t i = 0; i < kAttributes; ++i)
            if (at_[i].buffer && at_[i].buffer != kUnknown && !(look.attribute(i) == at_[i])) return 3 + int(i);
        return 0;
    }

private:
    void unbind(uint32_t k)
    {
        ++n.unbinds_done;
        waiting_ &= ~(1u << k);
        bound_[k] = 0;
        gl_.bind(kArray + k, 0);
    }

    Gl gl_;
    uint32_t bound_[2] = {kUnknown, kUnknown};
    uint32_t waiting_ = 0; // bit k: the game unbound kArray + k, the driver doesn't know yet
    uint32_t deleted_ = 0;
    Pointer at_[kAttributes];
};

} // namespace gl_binds
