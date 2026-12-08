#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace crux {

struct Expr;
struct Stmt;
struct MatchArm;
class AstArena;

// 8-byte tagged AST pointer:
// - bit 0 == 1 => slab-allocated inside an AstArena (destructor is a no-op; ~AstArena destroys)
// - bit 0 == 0 => heap-owned (destructor calls delete)
template <typename T> class AstPtr {
    uintptr_t ptr_ = 0;

    static constexpr uintptr_t kArenaBit = uintptr_t{1};

    explicit constexpr AstPtr(uintptr_t raw) noexcept : ptr_(raw) {}

    T* raw_ptr() const noexcept {
        // NOLINTNEXTLINE(performance-no-int-to-ptr): bit-0 tagged 8-byte AST pointer
        return reinterpret_cast<T*>(ptr_ & ~kArenaBit);
    }

  public:
    using element_type = T;

    constexpr AstPtr() noexcept = default;
    constexpr AstPtr(std::nullptr_t) noexcept : ptr_(0) {}
    AstPtr(const AstPtr&) = delete;
    AstPtr& operator=(const AstPtr&) = delete;

    AstPtr(AstPtr&& other) noexcept : ptr_(other.ptr_) {
        other.ptr_ = 0;
    }

    AstPtr& operator=(AstPtr&& other) noexcept {
        if (this != &other) {
            // Take ownership before deleting the old heap pointer: if `other` lives inside
            // `*this` (e.g. `p = std::move(p->args[0])`), calling reset() first would UAF `other`.
            T* old = raw_ptr();
            const bool old_arena = is_arena();
            ptr_ = other.ptr_;
            other.ptr_ = 0;
            if (old && !old_arena) {
                delete old;
            }
        }
        return *this;
    }

    AstPtr& operator=(std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    ~AstPtr() {
        reset();
    }

    static AstPtr from_arena(T* p) noexcept {
        assert((reinterpret_cast<uintptr_t>(p) & kArenaBit) == 0);
        return p ? AstPtr(reinterpret_cast<uintptr_t>(p) | kArenaBit) : AstPtr();
    }

    static AstPtr from_heap(T* p) noexcept {
        assert((reinterpret_cast<uintptr_t>(p) & kArenaBit) == 0);
        return AstPtr(reinterpret_cast<uintptr_t>(p));
    }

    static AstPtr from_heap(std::unique_ptr<T> p) noexcept {
        return from_heap(p.release());
    }

    bool is_arena() const noexcept {
        return (ptr_ & kArenaBit) != 0;
    }

    T* get() const noexcept {
        return raw_ptr();
    }

    T* operator->() const noexcept {
        return get();
    }

    T& operator*() const noexcept {
        return *get();
    }

    explicit operator bool() const noexcept {
        return get() != nullptr;
    }

    // Note: ~AstPtr() / reset() never dereference arena-tagged pointers (`arena == true`),
    // so freeing `Module::arena` before destroying `Module`'s AST vectors on move-assignment
    // is safe (members declared before `arena` still destroy after `arena` only if misused,
    // which is prevented by declaring `arena` and `retained_arenas` first in owning structs).
    void reset() noexcept {
        T* p = raw_ptr();
        const bool arena = is_arena();
        ptr_ = 0;
        if (p && !arena) {
            delete p;
        }
    }

    // Transfers ownership of a heap-owned pointer out of AstPtr.
    // Callers MUST ensure !is_arena().
    T* release_heap_raw() noexcept {
        assert(!is_arena());
        T* p = raw_ptr();
        ptr_ = 0;
        return p;
    }

    void swap(AstPtr& other) noexcept {
        std::swap(ptr_, other.ptr_);
    }

    bool operator==(const AstPtr& other) const noexcept {
        return get() == other.get();
    }

    bool operator==(std::nullptr_t) const noexcept {
        return get() == nullptr;
    }
};

template <typename T, size_t SlabCount = 128> class TypedSlabPool {
    struct Slab {
        std::byte* storage = nullptr;
        uint32_t used = 0;
    };
    std::vector<Slab> slabs_;

  public:
    TypedSlabPool() = default;
    ~TypedSlabPool() {
        destroy_all();
    }
    TypedSlabPool(const TypedSlabPool&) = delete;
    TypedSlabPool& operator=(const TypedSlabPool&) = delete;
    TypedSlabPool(TypedSlabPool&&) = delete;
    TypedSlabPool& operator=(TypedSlabPool&&) = delete;

    // Ensures backing slab capacity and returns the next unconstructed slot without advancing
    // `used`. Callers must only advance `used` after placement construction succeeds.
    T* reserve_slot() {
        static_assert(alignof(T) >= 8, "AST node alignment must keep pointer tag bit 0 clear");
        if (slabs_.empty() || slabs_.back().used == SlabCount) {
            slabs_.push_back(Slab{nullptr, 0});
            try {
                slabs_.back().storage = static_cast<std::byte*>(
                    ::operator new(sizeof(T) * SlabCount, std::align_val_t{alignof(T)}));
            } catch (...) {
                slabs_.pop_back();
                throw;
            }
        }
        Slab& slab = slabs_.back();
        return reinterpret_cast<T*>(slab.storage) + slab.used;
    }

    template <typename... Args> T* create(Args&&... args) {
        T* slot = reserve_slot();
        // AST node constructors never re-enter this pool, so committing `used` post-construction
        // preserves exception safety without leaving an unconstructed slot visible to
        // destroy_all().
        T* constructed = ::new (static_cast<void*>(slot)) T(std::forward<Args>(args)...);
        ++slabs_.back().used;
        return constructed;
    }

    void destroy_all() noexcept {
        for (size_t s = slabs_.size(); s > 0; --s) {
            Slab& slab = slabs_[s - 1];
            if (slab.storage) {
                T* base = reinterpret_cast<T*>(slab.storage);
                for (uint32_t i = slab.used; i > 0; --i) {
                    base[i - 1].~T();
                }
                ::operator delete(slab.storage, std::align_val_t{alignof(T)});
            }
        }
        slabs_.clear();
    }

    size_t allocated_count() const noexcept {
        size_t total = 0;
        for (const auto& slab : slabs_) {
            total += slab.used;
        }
        return total;
    }

    size_t allocated_bytes() const noexcept {
        return slabs_.size() * SlabCount * sizeof(T);
    }
};

class AstArena {
  public:
    TypedSlabPool<Expr, 128> exprs;
    TypedSlabPool<Stmt, 128> stmts;
    TypedSlabPool<MatchArm, 128> arms;

    AstArena();
    ~AstArena();

    size_t allocated_bytes() const noexcept;

    AstArena(const AstArena&) = delete;
    AstArena& operator=(const AstArena&) = delete;
    AstArena(AstArena&&) = delete;
    AstArena& operator=(AstArena&&) = delete;
};

// Thread-local active AST arena; nullptr => heap allocation.
inline thread_local AstArena* current_ast_arena = nullptr;

class AstArenaScope {
    AstArena* prev_ = nullptr;

  public:
    explicit AstArenaScope(AstArena* arena) noexcept : prev_(current_ast_arena) {
        current_ast_arena = arena;
    }
    ~AstArenaScope() {
        current_ast_arena = prev_;
    }
    AstArenaScope(const AstArenaScope&) = delete;
    AstArenaScope& operator=(const AstArenaScope&) = delete;
};

// Temporarily pauses arena allocation so shared_ptr<const Expr> subtrees are
// always heap-owned and cannot dangle when a Module arena is released.
class AstArenaPauseGuard {
    AstArena* prev_ = nullptr;

  public:
    AstArenaPauseGuard() noexcept : prev_(current_ast_arena) {
        current_ast_arena = nullptr;
    }
    ~AstArenaPauseGuard() {
        current_ast_arena = prev_;
    }
    AstArenaPauseGuard(const AstArenaPauseGuard&) = delete;
    AstArenaPauseGuard& operator=(const AstArenaPauseGuard&) = delete;
};

template <typename Holder> inline std::shared_ptr<AstArena>& ensure_arena(Holder& holder) {
    if (!holder.arena) {
        holder.arena = std::make_shared<AstArena>();
    }
    return holder.arena;
}

template <typename Node = Expr, typename... Args> inline AstPtr<Node> make_expr(Args&&... args) {
    if (current_ast_arena) {
        return AstPtr<Node>::from_arena(
            current_ast_arena->exprs.create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::from_heap(new Node(std::forward<Args>(args)...));
}

template <typename Node = Stmt, typename... Args> inline AstPtr<Node> make_stmt(Args&&... args) {
    if (current_ast_arena) {
        return AstPtr<Node>::from_arena(
            current_ast_arena->stmts.create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::from_heap(new Node(std::forward<Args>(args)...));
}

template <typename Node = MatchArm, typename... Args>
inline AstPtr<Node> make_match_arm(Args&&... args) {
    if (current_ast_arena) {
        return AstPtr<Node>::from_arena(
            current_ast_arena->arms.create(std::forward<Args>(args)...));
    }
    return AstPtr<Node>::from_heap(new Node(std::forward<Args>(args)...));
}

// Ensures root and its entire AST subtree are heap-owned before wrapping in shared_ptr.
// If any node in root is arena-owned, clones the subtree onto the heap under AstArenaPauseGuard.
std::shared_ptr<Expr> to_shared_expr(AstPtr<Expr>&& root);

} // namespace crux
