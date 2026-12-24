#pragma once
// Moving objects' boxes and what each of them overlaps, on several threads, in the game's order.
//
// When an object's box leaves the larger one its leaf in the broadphase's tree has, Bullet moves the leaf (btDbvtBroadphase::setAabb)
// and at once searches both trees for everything the leaf now overlaps; the pairs go to the pair list in the order the search meets
// them. That order comes from the shape the tree has at that moment: the next object's leaf changes it again. The search is most of
// the work, and to share it between threads it has to wait until all leaves are moved, when the shapes in between are gone.
//
// So the moves are done here, step for step as Bullet does them, and before a node is changed what it held is written down with the
// number of the move that changes it. A search for move k reads every node as it was after move k: where a node has notes of later
// moves, the oldest of those holds it. The trees are the same as after the game's own setAabb, bit for bit, and so is every
// search. Nodes a move takes out of a tree are given back to the game's heap after the searches, not before: earlier ones still read them.
//
// A node has 8 bytes nobody uses (padding behind its children); while a step runs they lead to its newest note. Pure but for the game's
// two heap functions; self_test() compares with the game's own setAabb before anything is trusted to it.
#include <emmintrin.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <utility>
#include <vector>

namespace exact_tree {

struct Node { // btDbvtNode
    double min[4], max[4];
    Node* parent;
    Node* c0; // childs[0]; a leaf's data: its proxy
    Node* c1; // childs[1]; null in a leaf
    uint32_t step, note; // padding in the game
};
static_assert(sizeof(Node) == 0x60 && offsetof(Node, parent) == 0x40 && offsetof(Node, c0) == 0x48 && offsetof(Node, c1) == 0x50);

struct Tree { // btDbvt, as far as it is used here
    Node* root;
    Node* spare; // m_free
    int lookahead, leaves;
};
static_assert(offsetof(Tree, lookahead) == 0x10 && offsetof(Tree, leaves) == 0x14);

struct Proxy { // btDbvtProxy
    void* object;
    int group, mask;
    uint64_t id[2];
    alignas(16) double min[4], max[4];
    Node* leaf;
    Proxy* links[2]; // before, after
    int stage;
};
static_assert(offsetof(Proxy, min) == 0x20 && offsetof(Proxy, max) == 0x40 && offsetof(Proxy, leaf) == 0x60 && offsetof(Proxy, links) == 0x68 && offsetof(Proxy, stage) == 0x78);

// btDbvtBroadphase
constexpr size_t kMoving = 0x08, kResting = 0x48, kStages = 0x88, kPairCache = 0xa0, kPrediction = 0xa8, kStage = 0xb0, kNewPairs = 0xc0, kUpdateCalls = 0xc8,
                 kUpdatesDone = 0xcc, kDeferred = 0xe5, kCleanup = 0xe6;
constexpr int kStageResting = 2;
constexpr double kMargin = 0.05; // gDbvtMargin

using Alloc_t = void*(__cdecl*)(size_t size, int alignment);
using Free_t = void(__cdecl*)(void*);

struct Found {
    void *a, *b; // proxies, as they go to the pair list
};

class Moves {
public:
    // Before a step's first move.
    void begin(uint8_t* broadphase, Alloc_t alloc, Free_t release)
    {
        bp_ = broadphase, alloc_ = alloc, free_ = release;
        if (!++step_) ++step_;
        notes_.clear(), moved_.clear(), roots_[0].clear(), roots_[1].clear();
    }
    // btDbvtBroadphase::setAabb but for its two searches: true = the leaf was moved, and moved() has one more.
    bool set_box(Proxy* p, const double* mn, const double* mx)
    {
        now_ = static_cast<uint32_t>(moved_.size());
        Node box; // the new one
        std::memcpy(box.min, mn, sizeof box.min), std::memcpy(box.max, mx, sizeof box.max);
        bool moved = false;
        Tree &moving = tree(kMoving), &resting = tree(kResting);
        if (p->stage == kStageResting) {
            Node* old = p->leaf;
            remove(resting, old);
            give_up(resting, old);
            resting.leaves--;
            Node* leaf = moving.spare;
            if (leaf) moving.spare = nullptr;
            else leaf = fresh();
            if (!leaf) return false;
            note(leaf);
            leaf->parent = nullptr, leaf->c1 = nullptr;
            std::memcpy(leaf->min, box.min, sizeof box.min), std::memcpy(leaf->max, box.max, sizeof box.max);
            leaf->c0 = reinterpret_cast<Node*>(p);
            insert(moving, moving.root, leaf);
            moving.leaves++;
            p->leaf = leaf;
            moved = true;
        } else {
            at<int>(kUpdateCalls)++;
            Node* leaf = p->leaf;
            if (overlap(leaf, &box)) {
                double v[3];
                const double ahead = at<double>(kPrediction);
                for (int i = 0; i < 3; ++i) {
                    v[i] = (p->max[i] - p->min[i]) * 0.5 * ahead;
                    if (mn[i] - p->min[i] < 0.0) v[i] = -v[i];
                }
                if (!inside(leaf, &box)) {
                    for (int i = 0; i < 3; ++i) box.min[i] -= kMargin, box.max[i] += kMargin;
                    for (int i = 0; i < 3; ++i) {
                        if (v[i] > 0.0) box.max[i] += v[i];
                        else box.min[i] += v[i];
                    }
                    moved = true;
                }
            } else {
                moved = true;
            }
            if (moved) {
                put(moving, leaf, box);
                at<int>(kUpdatesDone)++;
            }
        }
        // out of its stage's list, to the head of the current one's
        Proxy** stages = &at<Proxy*>(kStages);
        if (p->links[0]) p->links[0]->links[1] = p->links[1];
        else stages[p->stage] = p->links[1];
        if (p->links[1]) p->links[1]->links[0] = p->links[0];
        std::memcpy(p->min, mn, sizeof p->min), std::memcpy(p->max, mx, sizeof p->max);
        p->stage = at<int>(kStage);
        p->links[0] = nullptr, p->links[1] = stages[p->stage];
        if (stages[p->stage]) stages[p->stage]->links[0] = p;
        stages[p->stage] = p;
        if (moved) {
            bp_[kCleanup] = 1;
            moved_.push_back(p->leaf);
        }
        return moved;
    }
    size_t moved() const { return moved_.size(); }
    size_t notes() const { return notes_.size(); }
    // What move k's leaf overlapped right after it, in the order Bullet's search meets it. Any thread, once all moves are made.
    void search(size_t k, std::vector<const Node*>& stack, std::vector<Found>& out) const
    {
        const uint32_t when = static_cast<uint32_t>(k);
        const Node* leaf = moved_[k];
        const Node box = *view(leaf, when);
        search(root(1, when), leaf, box, when, stack, out);
        search(root(0, when), leaf, box, when, stack, out);
    }
    // After the searches: the nodes taken out go back to the heap.
    void end()
    {
        for (Node* n : given_up_) free_(n);
        given_up_.clear();
    }
    // For the check: a proxy whose leaf (its box, it) joins the resting tree, or goes there from the moving one, as Bullet's collide does.
    void rest(Proxy* p)
    {
        Tree &moving = tree(kMoving), &resting = tree(kResting);
        if (p->leaf) {
            remove(moving, p->leaf), give_up(moving, p->leaf), moving.leaves--;
            Proxy** stages = &at<Proxy*>(kStages);
            (p->links[0] ? p->links[0]->links[1] : stages[p->stage]) = p->links[1];
            if (p->links[1]) p->links[1]->links[0] = p->links[0];
        }
        Node* n = resting.spare;
        if (n) resting.spare = nullptr;
        else n = fresh();
        std::memcpy(n->min, p->min, sizeof n->min), std::memcpy(n->max, p->max, sizeof n->max);
        n->parent = n->c1 = nullptr, n->c0 = reinterpret_cast<Node*>(p);
        insert(resting, resting.root, n), resting.leaves++;
        Proxy** list = &at<Proxy*>(kStages) + kStageResting;
        p->leaf = n, p->stage = kStageResting, p->links[0] = nullptr, p->links[1] = *list;
        if (*list) (*list)->links[0] = p;
        *list = p;
    }

private:
    struct Root {
        uint32_t until;
        Node* node;
    };
    static constexpr uint32_t kNone = 0xffffffffu;

    template <class T> T& at(size_t offset) { return *reinterpret_cast<T*>(bp_ + offset); }
    Tree& tree(size_t offset) { return at<Tree>(offset); }

    // A note is a node as it was: `parent` holds which node it is of, `step` the move that changed it, `note` an older note.
    bool noted(const Node* n) const { return n->step == step_ && n->note < notes_.size() && notes_[n->note].parent == n; }
    void note(Node* n)
    {
        const bool has = noted(n);
        if (has && notes_[n->note].step == now_) return; // it was changed by this move already
        const uint32_t older = has ? n->note : kNone;
        notes_.push_back(*n);
        Node& o = notes_.back();
        o.parent = n, o.step = now_, o.note = older;
        n->step = step_, n->note = static_cast<uint32_t>(notes_.size() - 1);
    }
    // The node as it was after move k.
    const Node* view(const Node* n, uint32_t k) const
    {
        if (n->step != step_ || !noted(n)) return n;
        const Node* seen = n;
        for (uint32_t i = n->note; i != kNone; i = notes_[i].note) {
            if (notes_[i].step <= k) break;
            seen = &notes_[i];
        }
        return seen;
    }
    const Node* root(int which, uint32_t k) const
    {
        for (const Root& r : roots_[which])
            if (r.until > k) return r.node;
        return reinterpret_cast<const Tree*>(bp_ + (which ? kResting : kMoving))->root;
    }
    void set_root(Tree& t, Node* n)
    {
        roots_[&t == &tree(kResting)].push_back({now_, t.root}); // the first of one move counts: root() takes the first that fits
        t.root = n;
    }

    static bool overlap(const Node* a, const Node* b)
    {
        return !(b->max[0] < a->min[0] || a->max[0] < b->min[0] || b->max[1] < a->min[1] || a->max[1] < b->min[1] || b->max[2] < a->min[2] || a->max[2] < b->min[2]);
    }
    static bool inside(const Node* outer, const Node* n)
    {
        return outer->min[0] <= n->min[0] && outer->min[1] <= n->min[1] && outer->min[2] <= n->min[2] && outer->max[0] >= n->max[0] && outer->max[1] >= n->max[1] &&
               outer->max[2] >= n->max[2];
    }
    struct Box {
        __m128d min_xy, min_z, max_xy, max_z;
    };
    static Box merged(const Node* a, const Node* b) // Bullet's Merge: of two alike b's
    {
        return {_mm_min_pd(_mm_loadu_pd(a->min), _mm_loadu_pd(b->min)), _mm_min_sd(_mm_load_sd(a->min + 2), _mm_load_sd(b->min + 2)),
                _mm_max_pd(_mm_loadu_pd(a->max), _mm_loadu_pd(b->max)), _mm_max_sd(_mm_load_sd(a->max + 2), _mm_load_sd(b->max + 2))};
    }
    static void store(Node* n, const Box& b)
    {
        _mm_storeu_pd(n->min, b.min_xy), _mm_store_sd(n->min + 2, b.min_z), _mm_storeu_pd(n->max, b.max_xy), _mm_store_sd(n->max + 2, b.max_z);
    }
    static bool equal(const Node* n, const Box& b)
    {
        const __m128d xy = _mm_and_pd(_mm_cmpeq_pd(_mm_loadu_pd(n->min), b.min_xy), _mm_cmpeq_pd(_mm_loadu_pd(n->max), b.max_xy));
        return _mm_movemask_pd(xy) == 3 && _mm_comieq_sd(_mm_load_sd(n->min + 2), b.min_z) && _mm_comieq_sd(_mm_load_sd(n->max + 2), b.max_z);
    }
    static double distance(const Node* a, const Node* b) // Bullet's Proximity
    {
        const auto away = [&](int i) { return _mm_cvtsd_f64(_mm_andnot_pd(_mm_set_sd(-0.0), _mm_set_sd((a->min[i] + a->max[i]) - (b->min[i] + b->max[i])))); };
        return away(0) + away(1) + away(2);
    }

    Node* fresh()
    {
        auto* n = static_cast<Node*>(alloc_(sizeof(Node), 16));
        if (n) std::memset(n, 0, sizeof *n);
        return n;
    }
    // Bullet's deletenode: the node is the tree's spare one, and the last spare one goes to the heap; here later (end()).
    void give_up(Tree& t, Node* n)
    {
        if (t.spare) given_up_.push_back(t.spare);
        t.spare = n;
    }
    // removeleaf: where an insertion starts, null in an empty tree.
    Node* remove(Tree& t, Node* leaf)
    {
        if (leaf == t.root) {
            set_root(t, nullptr);
            return nullptr;
        }
        Node* parent = leaf->parent;
        Node* up = parent->parent;
        Node* sibling = parent->c1 != leaf ? parent->c1 : parent->c0;
        if (!up) {
            set_root(t, sibling);
            sibling->parent = nullptr;
            give_up(t, parent);
            return t.root;
        }
        note(up);
        (up->c1 == parent ? up->c1 : up->c0) = sibling;
        sibling->parent = up;
        give_up(t, parent);
        for (; up; up = up->parent) {
            const Box b = merged(up->c0, up->c1);
            const bool same = equal(up, b);
            if (!same) note(up);
            store(up, b);
            if (same) return up;
        }
        return t.root;
    }
    // insertleaf
    void insert(Tree& t, Node* from, Node* leaf)
    {
        if (!t.root) {
            set_root(t, leaf);
            leaf->parent = nullptr;
            return;
        }
        while (from->c1) from = distance(leaf, from->c0) < distance(leaf, from->c1) ? from->c0 : from->c1;
        Node* up = from->parent;
        Node* node = t.spare;
        if (node) t.spare = nullptr;
        else node = fresh();
        if (!node) return;
        note(node);
        node->parent = up;
        store(node, merged(leaf, from));
        if (!up) {
            node->c0 = from, from->parent = node;
            node->c1 = leaf, leaf->parent = node;
            set_root(t, node);
            return;
        }
        note(up);
        (up->c1 == from ? up->c1 : up->c0) = node;
        node->c0 = from, from->parent = node;
        node->c1 = leaf, leaf->parent = node;
        do {
            if (inside(up, node)) return;
            note(up);
            store(up, merged(up->c0, up->c1));
            node = up;
        } while ((up = node->parent) != nullptr);
    }
    // btDbvt::update
    void put(Tree& t, Node* leaf, const Node& box)
    {
        Node* from = remove(t, leaf);
        if (from) {
            if (t.lookahead >= 0)
                for (int i = 0; i < t.lookahead && from->parent; ++i) from = from->parent;
            else from = t.root;
        }
        note(leaf);
        std::memcpy(leaf->min, box.min, sizeof leaf->min), std::memcpy(leaf->max, box.max, sizeof leaf->max);
        insert(t, from, leaf);
    }
    // collideTTpersistentStack for a tree and one leaf.
    void search(const Node* from, const Node* leaf, const Node& box, uint32_t k, std::vector<const Node*>& stack, std::vector<Found>& out) const
    {
        if (!from) return;
        const __m128d min_xy = _mm_loadu_pd(box.min), max_xy = _mm_loadu_pd(box.max);
        stack.clear();
        for (const Node* n = from;;) {
            if (n != leaf) {
                const Node* v = view(n, k);
                const __m128d apart = _mm_or_pd(_mm_cmpgt_pd(_mm_loadu_pd(v->min), max_xy), _mm_cmpgt_pd(min_xy, _mm_loadu_pd(v->max)));
                if (!_mm_movemask_pd(apart) && v->min[2] <= box.max[2] && box.min[2] <= v->max[2]) {
                    if (v->c1) { // the second child first: Bullet takes the last one it wrote down
                        stack.push_back(v->c0);
                        n = v->c1;
                        continue;
                    }
                    out.push_back({v->c0, box.c0});
                }
            }
            if (stack.empty()) return;
            n = stack.back();
            stack.pop_back();
        }
    }

    uint8_t* bp_ = nullptr;
    Alloc_t alloc_ = nullptr;
    Free_t free_ = nullptr;
    uint32_t step_ = 0, now_ = 0;
    std::vector<Node> notes_;
    std::vector<Node*> moved_, given_up_;
    std::vector<Root> roots_[2]; // of the moving and the resting tree: what it was until a move
};

// --- the check against the game's own setAabb -------------------------------------------------------------------------------------------
using SetAabb_t = void(__fastcall*)(void* broadphase, void* proxy, const double* mn, const double* mx, void* dispatcher);

// A pair list that only writes down what it is told.
struct Recorder {
    void** vtable = table();
    std::vector<Found> found;
    static void* __fastcall add(Recorder* r, void* a, void* b)
    {
        r->found.push_back({a, b});
        return nullptr;
    }
    static void** table()
    {
        static void* slots[] = {nullptr, reinterpret_cast<void*>(&add), nullptr, nullptr};
        return slots;
    }
};
static_assert(offsetof(Recorder, vtable) == 0);

// Two trees alike: the same boxes, children in the same places, parents right, and of each pair of leaves same_leaf.
template <class SameLeaf> bool same_tree(const Node* a, const Node* b, const Node* up_a, const Node* up_b, SameLeaf&& same_leaf)
{
    std::vector<const Node*> stack{a, b, up_a, up_b};
    while (!stack.empty()) {
        up_b = stack.back(), stack.pop_back(), up_a = stack.back(), stack.pop_back(), b = stack.back(), stack.pop_back(), a = stack.back(), stack.pop_back();
        if (!a || !b) {
            if (a != b) return false;
            continue;
        }
        if (a->parent != up_a || b->parent != up_b || !a->c1 != !b->c1 || std::memcmp(a->min, b->min, 24) || std::memcmp(a->max, b->max, 24)) return false;
        if (!a->c1) {
            if (!same_leaf(a, b)) return false;
            continue;
        }
        for (const Node* const* n : {&a->c0, &a->c1}) {
            const Node* other = n == &a->c0 ? b->c0 : b->c1;
            stack.insert(stack.end(), {*n, other, a, b});
        }
    }
    return true;
}

// The same made-up objects moved about by the game's setAabb and by Moves: null = every pair in its place, both trees alike after each
// step; else what differs. `game` is the game's own function.
inline const char* self_test(SetAabb_t game, Alloc_t alloc, Free_t release, double prediction, int objects = 160, int steps = 30, unsigned seed = 1)
{
    struct Side {
        alignas(16) uint8_t bp[0x110] = {};
        std::vector<Proxy> proxies;
        Recorder recorder;
        Moves moves;
        void setup(int n, double ahead, Alloc_t a, Free_t f)
        {
            proxies.resize(size_t(n));
            for (size_t t : {kMoving, kResting}) *reinterpret_cast<int*>(bp + t + 0x10) = -1, bp[t + 0x38] = 1; // lookahead; the search array owns its memory
            *reinterpret_cast<double*>(bp + kPrediction) = ahead;
            *reinterpret_cast<void**>(bp + kPairCache) = &recorder;
            moves.begin(bp, a, f);
        }
    };
    std::mt19937 rng(seed);
    const auto real = [&](double lo, double hi) { return lo + (hi - lo) * double(rng()) / 4294967295.0; };
    auto g = std::make_unique<Side>(), o = std::make_unique<Side>();
    g->setup(objects, prediction, alloc, release), o->setup(objects, prediction, alloc, release);
    struct alignas(16) Box { double min[4], max[4]; };
    std::vector<Box> box(static_cast<size_t>(objects));
    const auto place = [&](Box& b) {
        const double size = real(0, 1) < 0.1 ? 12 : 1.5;
        for (int i = 0; i < 3; ++i) b.min[i] = real(-6, 6), b.max[i] = b.min[i] + real(0.1, size);
        b.min[3] = b.max[3] = 0;
    };
    for (int i = 0; i < objects; ++i) {
        place(box[size_t(i)]);
        for (Side* s : {g.get(), o.get()}) {
            Proxy& p = s->proxies[size_t(i)];
            std::memcpy(p.min, box[size_t(i)].min, 32), std::memcpy(p.max, box[size_t(i)].max, 32);
            s->moves.rest(&p);
        }
    }
    const char* wrong = nullptr;
    size_t pairs = 0;
    std::vector<const Node*> stack;
    std::vector<Found> found;
    for (int step = 0; step < steps && !wrong; ++step) {
        for (Side* s : {g.get(), o.get()}) *reinterpret_cast<int*>(s->bp + kStage) = step & 1, s->recorder.found.clear();
        found.clear();
        o->moves.end(), o->moves.begin(o->bp, alloc, release);
        for (int i = 0; i < objects; ++i) {
            Box& b = box[size_t(i)];
            const unsigned what = rng() % 16;
            if (what == 0) place(b);
            else if (what < 10)
                for (int k = 0; k < 3; ++k) {
                    const double by = real(-1, 1) * (what < 6 ? 0.03 : 0.4);
                    b.min[k] += by, b.max[k] += by;
                }
            else if (what == 10 || (step == 0 && what & 1)) continue; // not set in this step
            game(g->bp, &g->proxies[size_t(i)], b.min, b.max, nullptr);
            o->moves.set_box(&o->proxies[size_t(i)], b.min, b.max);
        }
        for (size_t k = 0; k < o->moves.moved(); ++k) o->moves.search(k, stack, found);
        const auto number = [](const Side& s, const void* p) { return static_cast<const Proxy*>(p) - s.proxies.data(); };
        if (found.size() != g->recorder.found.size()) wrong = "another number of pairs";
        for (size_t k = 0; k < found.size() && !wrong; ++k)
            if (number(*o, found[k].a) != number(*g, g->recorder.found[k].a) || number(*o, found[k].b) != number(*g, g->recorder.found[k].b)) wrong = "another pair";
        pairs += found.size();
        for (size_t t : {kMoving, kResting}) {
            const Tree &a = *reinterpret_cast<const Tree*>(g->bp + t), &b = *reinterpret_cast<const Tree*>(o->bp + t);
            if (!wrong && (a.leaves != b.leaves || !same_tree(a.root, b.root, nullptr, nullptr, [&](const Node* x, const Node* y) { return number(*g, x->c0) == number(*o, y->c0); })))
                wrong = "another tree";
        }
        if (!wrong && (std::memcmp(g->bp + kUpdateCalls, o->bp + kUpdateCalls, 8) || g->bp[kCleanup] != o->bp[kCleanup])) wrong = "other counters";
        for (int i = 0; i < objects && !wrong; ++i) {
            const Proxy &a = g->proxies[size_t(i)], &b = o->proxies[size_t(i)];
            for (int k : {0, 1})
                if ((a.links[k] ? number(*g, a.links[k]) : -1) != (b.links[k] ? number(*o, b.links[k]) : -1)) wrong = "another list of objects";
            if (a.stage != b.stage || std::memcmp(a.min, b.min, 64)) wrong = "another object";
        }
        o->moves.end();
        for (int i = 0; i < objects; ++i) // some come to rest
            if (o->proxies[size_t(i)].stage != kStageResting && rng() % 12 == 0)
                for (Side* s : {g.get(), o.get()}) s->moves.rest(&s->proxies[size_t(i)]);
    }
    if (!wrong && pairs < size_t(objects)) wrong = "hardly any pairs";
    for (Side* s : {g.get(), o.get()}) {
        s->moves.end();
        for (size_t t : {kMoving, kResting}) {
            Tree& tree = *reinterpret_cast<Tree*>(s->bp + t);
            std::vector<Node*> all;
            if (tree.root) all.push_back(tree.root);
            while (!all.empty()) {
                Node* n = all.back();
                all.pop_back();
                if (n->c1) all.push_back(n->c0), all.push_back(n->c1);
                release(n);
            }
            if (tree.spare) release(tree.spare);
            if (void* mem = *reinterpret_cast<void**>(s->bp + t + 0x30)) release(mem); // the array the game searches with
        }
    }
    return wrong;
}

} // namespace exact_tree
