#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace state_lookup {

struct Node { // an element of the game's XML tree (rapidxml)
    const char* name;
    const char* value;
    size_t name_size, value_size;
    const Node* parent;
    int type;
    const Node *first_child, *last_child;
    const void *first_attribute, *last_attribute;
    const Node *previous, *next;
};
static_assert(offsetof(Node, name_size) == 0x10 && offsetof(Node, parent) == 0x20 && offsetof(Node, first_child) == 0x30 && offsetof(Node, next) == 0x58);

constexpr uint32_t kNone = 0xffffffff;

// the number of a name "c_<number>" as "%u" prints it, or kNone
inline uint32_t number_of(const char* s, size_t n)
{
    if (!s || n < 3 || n > 12 || s[0] != 'c' || s[1] != '_' || (s[2] == '0' && n > 3)) return kNone;
    uint64_t v = 0;
    for (size_t i = 2; i < n; ++i) {
        if (s[i] < '0' || s[i] > '9') return kNone;
        v = v * 10 + uint32_t(s[i] - '0');
    }
    return v < kNone ? uint32_t(v) : kNone;
}

// What the game does: the first child of that name, from the start of the list.
inline const Node* search(const Node* parent, const char* name)
{
    const size_t n = std::strlen(name);
    for (const Node* c = parent->first_child; c; c = c->next)
        if ((c->name ? c->name_size : 0) == n && !std::memcmp(c->name ? c->name : "", name, n)) return c;
    return nullptr;
}

// One reading of one body: the game asks for c_0, c_1, c_2 ... in turn, each time in the same parent. At c_0 the children are walked once;
// where their numbers only go up (as the game writes them) no name is there twice and a walk beside the questions finds each. Anything else
// - another order, a question out of turn, another parent - is not answered: the game searches. Nothing of the tree is touched but at
// c_0 and in the questions that follow it without a gap, so a tree that is gone is never read.
class Reading {
public:
    // true: child is what the game's search would find (nullptr: there is none)
    bool find(const void* xml, const Node* parent, const char* name, const Node*& child)
    {
        const uint32_t number = number_of(name, std::strlen(name));
        if (number == 0) begin(xml, parent);
        if (number == kNone || !on_ || xml != xml_ || parent != parent_ || number != next_) return on_ = false;
        ++next_;
        while (at_ < found_.size() && found_[at_].number < number) ++at_;
        child = at_ < found_.size() && found_[at_].number == number ? found_[at_].node : nullptr;
        return true;
    }
    size_t states() const { return found_.size(); }
    uint32_t asked() const { return next_; }

private:
    struct Found {
        uint32_t number;
        const Node* node;
    };
    void begin(const void* xml, const Node* parent)
    {
        xml_ = xml, parent_ = parent, next_ = 0, at_ = 0;
        found_.clear();
        on_ = true;
        for (const Node* c = parent->first_child; c; c = c->next) {
            const uint32_t n = number_of(c->name, c->name ? c->name_size : 0);
            if (n == kNone) continue;
            if (!found_.empty() && n <= found_.back().number) {
                on_ = false;
                return;
            }
            try {
                found_.push_back({n, c});
            } catch (...) { // no memory: the game searches
                on_ = false;
                return;
            }
        }
    }
    const void* xml_ = nullptr;
    const Node* parent_ = nullptr;
    std::vector<Found> found_;
    size_t at_ = 0;
    uint32_t next_ = 0;
    bool on_ = false;
};

} // namespace state_lookup
