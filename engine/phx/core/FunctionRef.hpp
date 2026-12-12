#pragma once
// A non-owning reference to a callable, for callbacks run inside the call they are passed to
// (std::function would copy the lambda, and allocate when its captures do not fit inline).
// The callable must outlive the call; never store one.
#include <memory>
#include <type_traits>
#include <utility>

namespace phx {

template <class Signature> class FunctionRef;

template <class R, class... A> class FunctionRef<R(A...)> {
public:
    FunctionRef() = default;
    template <class F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, FunctionRef> && std::is_invocable_r_v<R, F&, A...>)
    FunctionRef(F&& f) : object_(const_cast<void*>(static_cast<const void*>(std::addressof(f)))), call_([](void* o, A... a) -> R { return (*static_cast<std::remove_reference_t<F>*>(o))(std::forward<A>(a)...); }) {}
    R operator()(A... a) const { return call_(object_, std::forward<A>(a)...); }
    explicit operator bool() const { return call_ != nullptr; }

private:
    void* object_ = nullptr;
    R (*call_)(void*, A...) = nullptr;
};

} // namespace phx
