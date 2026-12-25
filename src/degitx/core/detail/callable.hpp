#pragma once

// Helpers shared by the type-erased callables (FunctionRef, InplaceFunction).

#include <functional>
#include <type_traits>
#include <utility>

namespace degitx::detail {

// Parameter type of a type-erased trampoline for a signature parameter `T`: small trivially
// copyable values are passed by value (in registers), everything else by reference, so a
// by-value `std::string` parameter is moved exactly once from the caller to the target.
// References are passed as they are: what they refer to may be an incomplete type.
template <class T>
struct ForwardParamOf {
    using Type =
        std::conditional_t<std::is_trivially_copyable_v<T> && sizeof(T) <= 2 * sizeof(void*), T,
                           T&&>;
};
template <class T>
    requires std::is_reference_v<T>
struct ForwardParamOf<T> {
    using Type = T;
};
template <class T>
using ForwardParam = typename ForwardParamOf<T>::Type;

// std::invoke_r is C++23.
template <class R, class F, class... Args>
constexpr R invoke_r(F&& fn,
                     Args&&... args) noexcept(std::is_nothrow_invocable_r_v<R, F, Args...>) {
    if constexpr (std::is_void_v<R>) {
        std::invoke(std::forward<F>(fn), std::forward<Args>(args)...);
    } else {
        return std::invoke(std::forward<F>(fn), std::forward<Args>(args)...);
    }
}

// A plain function or a pointer to one (not a member pointer, not a function object).
template <class F>
concept FunctionOrFunctionPointer =
    std::is_function_v<std::remove_pointer_t<std::remove_cvref_t<F>>>;

} // namespace degitx::detail
