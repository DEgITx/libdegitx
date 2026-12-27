#pragma once

// Result<T>: a value of type T or a degitx::Error. Its API mirrors the C++23
// std::expected<T, Error> (has_value, value, error, value_or, and_then, transform, or_else,
// transform_error), so a later switch is mechanical. Status = Result<void>.
//
//     Result<Config> load_config(std::string_view path) {
//         DEGITX_TRY_ASSIGN(std::string text, read_file(path));
//         DEGITX_TRY(validate(text));
//         if (text.empty()) {
//             return Error{Errc::parse_error, "empty config"};   // or: return Errc::parse_error;
//         }
//         return parse(text);
//     }
//
// Access rules: value() on an error is a checked failure in every build (the message includes
// the error); operator* and operator-> on an error assert in debug builds and are undefined
// behaviour otherwise, as in std::expected; error() on a value is a checked failure.
//
// Assignment and emplace are exception-safe: if constructing the new value throws, the Result
// keeps its previous state.
//
// Propagation macros (the enclosing function returns a Result or Status; in coroutines use the
// DEGITX_CO_ variants, which use co_return):
//   DEGITX_TRY(expr)                 evaluates expr (a Result); on error returns the error.
//   DEGITX_TRY_ASSIGN(decl, expr)    as above, then `decl = <the value>` in the current scope;
//                                    decl may declare a variable (`auto x`) or name one.
// Both use unique internal names, so several may appear on one line. TRY_ASSIGN keeps the
// moved-from Result in the enclosing scope under that internal name (unavoidable without
// statement expressions). A decl containing a comma (`std::pair<A, B> p`) must use `auto`.

#include <degitx/core/assert.hpp>
#include <degitx/core/error.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/scope_exit.hpp>

#include <cstddef>
#include <functional>
#include <initializer_list>
#include <memory>
#include <source_location>
#include <string_view>
#include <type_traits>
#include <utility>

namespace degitx {

template <class T>
class Result;

using Status = Result<void>;

// Selects the error-constructing overloads: Result<T>{kUnexpect, Errc::parse_error, "text"}.
struct UnexpectTag {
    explicit UnexpectTag() = default;
};
inline constexpr UnexpectTag kUnexpect{};

namespace detail {

template <class T>
inline constexpr bool kIsResult = false;
template <class T>
inline constexpr bool kIsResult<Result<T>> = true;

// The location is passed by value: a reference made MSVC write it to the stack before every check,
// not just the failing ones.
[[noreturn]] DEGITX_API DEGITX_COLD DEGITX_NOINLINE void
bad_result_access(const Error& error, std::source_location location) noexcept;

[[noreturn]] DEGITX_API DEGITX_COLD DEGITX_NOINLINE void
bad_error_access(std::source_location location) noexcept;

// A bool as wide as a pointer, which takes no more room in a Result than a bool with its padding.
// MSVC copies the padding too: it reads eight bytes where only one has just been written, and the
// load waits for the store. Returning a value through three calls took 8.3 ns instead of 5.2.
class WideBool {
public:
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): stands in for a bool
    constexpr WideBool(bool value) noexcept : bits_(value ? 1U : 0U) {}
    // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions): as above
    constexpr operator bool() const noexcept { return bits_ != 0; }

private:
    std::size_t bits_;
};

// Copies the error out of an lvalue Result, moves it out of an rvalue one.
template <class R>
[[nodiscard]] constexpr Error take_error(R&& result) noexcept {
    return std::forward<R>(result).error();
}

} // namespace detail

template <class T>
class [[nodiscard]] Result {
    static_assert(std::is_object_v<T> && !std::is_array_v<T>,
                  "Result<T>: T must be a non-array object type");
    static_assert(!std::is_same_v<std::remove_cv_t<T>, Error> &&
                      !std::is_same_v<std::remove_cv_t<T>, Errc> &&
                      !std::is_same_v<std::remove_cv_t<T>, UnexpectTag> &&
                      !std::is_same_v<std::remove_cv_t<T>, std::in_place_t>,
                  "Result<T>: T must not be an error or tag type");
    static_assert(!detail::kIsResult<std::remove_cv_t<T>>, "Result<T>: T must not be a Result");

    template <class U>
    friend class Result;

public:
    using value_type = T;
    using error_type = Error;

    template <class U>
    using rebind = Result<U>;

    // --- Construction ----------------------------------------------------------------------

    constexpr Result() noexcept(std::is_nothrow_default_constructible_v<T>)
        requires std::is_default_constructible_v<T>
        : value_(), has_value_(true) {}

    constexpr Result(const Result& other) noexcept(std::is_nothrow_copy_constructible_v<T>)
        requires std::is_copy_constructible_v<T>
        : has_value_(other.has_value_) {
        if (has_value_) {
            std::construct_at(std::addressof(value_), other.value_);
        } else {
            std::construct_at(std::addressof(error_), other.error_);
        }
    }

    constexpr Result(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
        requires std::is_move_constructible_v<T>
        : has_value_(other.has_value_) {
        if (has_value_) {
            std::construct_at(std::addressof(value_), std::move(other.value_));
        } else {
            std::construct_at(std::addressof(error_), std::move(other.error_));
        }
    }

    template <class U = std::remove_cv_t<T>>
        requires(!std::is_same_v<std::remove_cvref_t<U>, Result> &&
                 !std::is_same_v<std::remove_cvref_t<U>, std::in_place_t> &&
                 !std::is_same_v<std::remove_cvref_t<U>, UnexpectTag> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Error> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Errc> && std::is_constructible_v<T, U>)
    constexpr explicit(!std::is_convertible_v<U, T>)
        Result(U&& value) noexcept(std::is_nothrow_constructible_v<T, U>)
        : value_(std::forward<U>(value)), has_value_(true) {}

    template <class... Args>
        requires std::is_constructible_v<T, Args...>
    constexpr explicit Result(std::in_place_t /*tag*/,
                              Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>)
        : value_(std::forward<Args>(args)...), has_value_(true) {}

    template <class U, class... Args>
        requires std::is_constructible_v<T, std::initializer_list<U>&, Args...>
    constexpr explicit Result(std::in_place_t /*tag*/, std::initializer_list<U> list,
                              Args&&... args)
        : value_(list, std::forward<Args>(args)...), has_value_(true) {}

    // An error: `return error;`, `return Errc::not_found;`.
    constexpr Result(const Error& error) noexcept : error_(error), has_value_(false) {}
    constexpr Result(Error&& error) noexcept : error_(std::move(error)), has_value_(false) {}
    constexpr Result(Errc code) noexcept : error_(code), has_value_(false) {}

    // A literal is a parameter of its own: forwarded as a reference, it would not be a constant.
    constexpr explicit Result(UnexpectTag /*tag*/, Errc code, StaticText description) noexcept
        : error_(code, description), has_value_(false) {}
    template <class... Args>
        requires(!detail::kIsConstArray<Args> && ...) && std::is_constructible_v<Error, Args...>
    constexpr explicit Result(UnexpectTag /*tag*/, Args&&... args)
        : error_(std::forward<Args>(args)...), has_value_(false) {}

    constexpr ~Result() { destroy(); }

    // --- Assignment ------------------------------------------------------------------------

    constexpr Result& operator=(const Result& other)
        requires std::is_copy_constructible_v<T> && std::is_copy_assignable_v<T>
    {
        if (has_value_ && other.has_value_) {
            value_ = other.value_;
        } else if (has_value_) {
            assign_error(other.error_);
        } else if (other.has_value_) {
            reinit_value(other.value_);
        } else {
            error_ = other.error_;
        }
        return *this;
    }

    constexpr Result& operator=(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                                         std::is_nothrow_move_assignable_v<T>)
        requires std::is_move_constructible_v<T> && std::is_move_assignable_v<T>
    {
        if (has_value_ && other.has_value_) {
            value_ = std::move(other.value_);
        } else if (has_value_) {
            assign_error(std::move(other.error_));
        } else if (other.has_value_) {
            reinit_value(std::move(other.value_));
        } else {
            error_ = std::move(other.error_);
        }
        return *this;
    }

    template <class U = std::remove_cv_t<T>>
        requires(!std::is_same_v<std::remove_cvref_t<U>, Result> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Error> &&
                 !std::is_same_v<std::remove_cvref_t<U>, Errc> && std::is_constructible_v<T, U> &&
                 std::is_assignable_v<T&, U>)
    constexpr Result& operator=(U&& value) {
        if (has_value_) {
            value_ = std::forward<U>(value);
        } else {
            reinit_value(std::forward<U>(value));
        }
        return *this;
    }

    constexpr Result& operator=(const Error& error) noexcept {
        set_error(error);
        return *this;
    }
    constexpr Result& operator=(Error&& error) noexcept {
        set_error(std::move(error));
        return *this;
    }
    constexpr Result& operator=(Errc code) noexcept {
        set_error(Error{code});
        return *this;
    }

    // Replaces the content with a value constructed from `args`. Strong guarantee.
    template <class... Args>
        requires std::is_constructible_v<T, Args...>
    constexpr T& emplace(Args&&... args) {
        if (has_value_) {
            if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
                std::destroy_at(std::addressof(value_));
                std::construct_at(std::addressof(value_), std::forward<Args>(args)...);
            } else {
                T tmp(std::forward<Args>(args)...);
                value_ = std::move(tmp);
            }
        } else {
            reinit_value(std::forward<Args>(args)...);
        }
        return value_;
    }

    // --- Observers -------------------------------------------------------------------------

    [[nodiscard]] constexpr bool has_value() const noexcept { return has_value_; }
    constexpr explicit operator bool() const noexcept { return has_value_; }

    [[nodiscard]] constexpr T* operator->() noexcept {
        DEGITX_ASSERT(has_value_);
        return std::addressof(value_);
    }
    [[nodiscard]] constexpr const T* operator->() const noexcept {
        DEGITX_ASSERT(has_value_);
        return std::addressof(value_);
    }
    [[nodiscard]] constexpr T& operator*() & noexcept {
        DEGITX_ASSERT(has_value_);
        return value_;
    }
    [[nodiscard]] constexpr const T& operator*() const& noexcept {
        DEGITX_ASSERT(has_value_);
        return value_;
    }
    [[nodiscard]] constexpr T&& operator*() && noexcept {
        DEGITX_ASSERT(has_value_);
        return std::move(value_);
    }
    [[nodiscard]] constexpr const T&& operator*() const&& noexcept {
        DEGITX_ASSERT(has_value_);
        return std::move(value_);
    }

    [[nodiscard]] constexpr T&
    value(const std::source_location& location = std::source_location::current()) & {
        check_value(location);
        return value_;
    }
    [[nodiscard]] constexpr const T&
    value(const std::source_location& location = std::source_location::current()) const& {
        check_value(location);
        return value_;
    }
    [[nodiscard]] constexpr T&&
    value(const std::source_location& location = std::source_location::current()) && {
        check_value(location);
        return std::move(value_);
    }
    [[nodiscard]] constexpr const T&&
    value(const std::source_location& location = std::source_location::current()) const&& {
        check_value(location);
        return std::move(value_);
    }

    [[nodiscard]] constexpr Error&
    error(const std::source_location& location = std::source_location::current()) & {
        check_error(location);
        return error_;
    }
    [[nodiscard]] constexpr const Error&
    error(const std::source_location& location = std::source_location::current()) const& {
        check_error(location);
        return error_;
    }
    [[nodiscard]] constexpr Error&&
    error(const std::source_location& location = std::source_location::current()) && {
        check_error(location);
        return std::move(error_);
    }
    [[nodiscard]] constexpr const Error&&
    error(const std::source_location& location = std::source_location::current()) const&& {
        check_error(location);
        return std::move(error_);
    }

    template <class U>
    [[nodiscard]] constexpr T value_or(U&& fallback) const& {
        static_assert(std::is_copy_constructible_v<T> && std::is_convertible_v<U, T>);
        return has_value_ ? value_ : static_cast<T>(std::forward<U>(fallback));
    }
    template <class U>
    [[nodiscard]] constexpr T value_or(U&& fallback) && {
        static_assert(std::is_move_constructible_v<T> && std::is_convertible_v<U, T>);
        return has_value_ ? std::move(value_) : static_cast<T>(std::forward<U>(fallback));
    }

    // --- Monadic operations (std::expected semantics) --------------------------------------

    // f(value) -> Result<U>; an error is passed through.
    template <class F>
    constexpr auto and_then(F&& f) & {
        return and_then_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr auto and_then(F&& f) const& {
        return and_then_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr auto and_then(F&& f) && {
        return and_then_impl(std::move(*this), std::forward<F>(f));
    }
    template <class F>
    constexpr auto and_then(F&& f) const&& {
        return and_then_impl(std::move(*this), std::forward<F>(f));
    }

    // f(value) -> U (possibly void), wrapped into Result<U>; an error is passed through.
    template <class F>
    constexpr auto transform(F&& f) & {
        return transform_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr auto transform(F&& f) const& {
        return transform_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr auto transform(F&& f) && {
        return transform_impl(std::move(*this), std::forward<F>(f));
    }
    template <class F>
    constexpr auto transform(F&& f) const&& {
        return transform_impl(std::move(*this), std::forward<F>(f));
    }

    // f(error) -> Result<T> (recovery); a value is passed through.
    template <class F>
    constexpr Result or_else(F&& f) const& {
        return or_else_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr Result or_else(F&& f) && {
        return or_else_impl(std::move(*this), std::forward<F>(f));
    }

    // f(error) -> Error; a value is passed through.
    template <class F>
    constexpr Result transform_error(F&& f) const& {
        return transform_error_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr Result transform_error(F&& f) && {
        return transform_error_impl(std::move(*this), std::forward<F>(f));
    }

    // Adds context to an error (see Error::with_context); a value is passed through.
    //     DEGITX_TRY(read_file(path).with_context("loading config"));
    [[nodiscard]] Result with_context(std::string_view what) && {
        if (!has_value_) {
            error_ = std::move(error_).with_context(what);
        }
        return std::move(*this);
    }

    // --- Comparison ------------------------------------------------------------------------

    template <class U>
        requires(!std::is_void_v<U>)
    friend constexpr bool operator==(const Result& a, const Result<U>& b) {
        if (a.has_value_ != b.has_value()) {
            return false;
        }
        return a.has_value_ ? static_cast<bool>(a.value_ == *b) : a.error_ == b.error();
    }

    template <class U>
        requires(!detail::kIsResult<U> && !std::is_same_v<U, Error> && !std::is_same_v<U, Errc>)
    friend constexpr bool operator==(const Result& a, const U& value) {
        return a.has_value_ && static_cast<bool>(a.value_ == value);
    }

    friend constexpr bool operator==(const Result& a, const Error& error) noexcept {
        return !a.has_value_ && a.error_ == error;
    }

    friend constexpr bool operator==(const Result& a, Errc code) noexcept {
        return !a.has_value_ && a.error_ == code;
    }

private:
    constexpr void destroy() noexcept {
        if (has_value_) {
            std::destroy_at(std::addressof(value_));
        } else {
            std::destroy_at(std::addressof(error_));
        }
    }

    constexpr void check_value(const std::source_location& location) const noexcept {
        if (!has_value_) [[unlikely]] {
            detail::bad_result_access(error_, location);
        }
    }

    constexpr void check_error(const std::source_location& location) const noexcept {
        if (has_value_) [[unlikely]] {
            detail::bad_error_access(location);
        }
    }

    // Value -> error. The error is copied out first: it may alias a part of the value.
    template <class E>
    constexpr void assign_error(E&& error) noexcept {
        Error copy{std::forward<E>(error)};
        std::destroy_at(std::addressof(value_));
        std::construct_at(std::addressof(error_), std::move(copy));
        has_value_ = false;
    }

    template <class E>
    constexpr void set_error(E&& error) noexcept {
        if (has_value_) {
            assign_error(std::forward<E>(error));
        } else {
            error_ = std::forward<E>(error);
        }
    }

    // Error -> value with the strong guarantee: if constructing T throws, the error stays.
    template <class... Args>
    constexpr void reinit_value(Args&&... args) {
        if constexpr (std::is_nothrow_constructible_v<T, Args...>) {
            std::destroy_at(std::addressof(error_));
            std::construct_at(std::addressof(value_), std::forward<Args>(args)...);
        } else if constexpr (std::is_nothrow_move_constructible_v<T>) {
            T tmp(std::forward<Args>(args)...);
            std::destroy_at(std::addressof(error_));
            std::construct_at(std::addressof(value_), std::move(tmp));
        } else {
            Error saved{std::move(error_)};
            std::destroy_at(std::addressof(error_));
            ScopeExit restore{
                [&]() noexcept { std::construct_at(std::addressof(error_), std::move(saved)); }};
            std::construct_at(std::addressof(value_), std::forward<Args>(args)...);
            restore.release();
        }
        has_value_ = true;
    }

    template <class Self, class F>
    static constexpr auto and_then_impl(Self&& self, F&& f) {
        using Value = decltype((std::forward<Self>(self).value_));
        using R = std::remove_cvref_t<std::invoke_result_t<F, Value>>;
        static_assert(detail::kIsResult<R>, "and_then: the function must return a Result");
        if (self.has_value_) {
            return std::invoke(std::forward<F>(f), std::forward<Self>(self).value_);
        }
        return R{kUnexpect, std::forward<Self>(self).error_};
    }

    template <class Self, class F>
    static constexpr auto transform_impl(Self&& self, F&& f) {
        using Value = decltype((std::forward<Self>(self).value_));
        using U = std::remove_cv_t<std::invoke_result_t<F, Value>>;
        if (!self.has_value_) {
            return Result<U>{kUnexpect, std::forward<Self>(self).error_};
        }
        if constexpr (std::is_void_v<U>) {
            std::invoke(std::forward<F>(f), std::forward<Self>(self).value_);
            return Result<U>{};
        } else {
            return Result<U>{std::in_place,
                             std::invoke(std::forward<F>(f), std::forward<Self>(self).value_)};
        }
    }

    template <class Self, class F>
    static constexpr Result or_else_impl(Self&& self, F&& f) {
        using ErrorRef = decltype((std::forward<Self>(self).error_));
        using R = std::remove_cvref_t<std::invoke_result_t<F, ErrorRef>>;
        static_assert(std::is_same_v<R, Result>, "or_else: the function must return Result<T>");
        if (self.has_value_) {
            return Result{std::in_place, std::forward<Self>(self).value_};
        }
        return std::invoke(std::forward<F>(f), std::forward<Self>(self).error_);
    }

    template <class Self, class F>
    static constexpr Result transform_error_impl(Self&& self, F&& f) {
        using ErrorRef = decltype((std::forward<Self>(self).error_));
        static_assert(std::is_same_v<std::remove_cvref_t<std::invoke_result_t<F, ErrorRef>>, Error>,
                      "transform_error: the function must return an Error");
        if (self.has_value_) {
            return Result{std::in_place, std::forward<Self>(self).value_};
        }
        return Result{kUnexpect, std::invoke(std::forward<F>(f), std::forward<Self>(self).error_)};
    }

    // Anonymous union members count as public for clang-tidy; they are private to Result.
    union {
        T value_;     // NOLINT(readability-identifier-naming)
        Error error_; // NOLINT(readability-identifier-naming)
    };
    detail::WideBool has_value_;
};

// Status: success or an Error.
template <>
class [[nodiscard]] Result<void> {
    template <class U>
    friend class Result;

public:
    using value_type = void;
    using error_type = Error;

    template <class U>
    using rebind = Result<U>;

    constexpr Result() noexcept : has_value_(true) {}
    constexpr explicit Result(std::in_place_t /*tag*/) noexcept : has_value_(true) {}

    constexpr Result(const Result& other) noexcept : has_value_(other.has_value_) {
        if (!has_value_) {
            std::construct_at(std::addressof(error_), other.error_);
        }
    }
    constexpr Result(Result&& other) noexcept : has_value_(other.has_value_) {
        if (!has_value_) {
            std::construct_at(std::addressof(error_), std::move(other.error_));
        }
    }

    constexpr Result(const Error& error) noexcept : error_(error), has_value_(false) {}
    constexpr Result(Error&& error) noexcept : error_(std::move(error)), has_value_(false) {}
    constexpr Result(Errc code) noexcept : error_(code), has_value_(false) {}

    // A literal is a parameter of its own: forwarded as a reference, it would not be a constant.
    constexpr explicit Result(UnexpectTag /*tag*/, Errc code, StaticText description) noexcept
        : error_(code, description), has_value_(false) {}
    template <class... Args>
        requires(!detail::kIsConstArray<Args> && ...) && std::is_constructible_v<Error, Args...>
    constexpr explicit Result(UnexpectTag /*tag*/, Args&&... args)
        : error_(std::forward<Args>(args)...), has_value_(false) {}

    constexpr ~Result() {
        if (!has_value_) {
            std::destroy_at(std::addressof(error_));
        }
    }

    constexpr Result& operator=(const Result& other) noexcept {
        if (other.has_value_) {
            emplace();
        } else {
            set_error(other.error_);
        }
        return *this;
    }
    constexpr Result& operator=(Result&& other) noexcept {
        if (other.has_value_) {
            emplace();
        } else {
            set_error(std::move(other.error_));
        }
        return *this;
    }
    constexpr Result& operator=(const Error& error) noexcept {
        set_error(error);
        return *this;
    }
    constexpr Result& operator=(Error&& error) noexcept {
        set_error(std::move(error));
        return *this;
    }
    constexpr Result& operator=(Errc code) noexcept {
        set_error(Error{code});
        return *this;
    }

    // Becomes a success.
    constexpr void emplace() noexcept {
        if (!has_value_) {
            std::destroy_at(std::addressof(error_));
            has_value_ = true;
        }
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return has_value_; }
    constexpr explicit operator bool() const noexcept { return has_value_; }

    constexpr void operator*() const noexcept { DEGITX_ASSERT(has_value_); }

    constexpr void
    value(const std::source_location& location = std::source_location::current()) const {
        if (!has_value_) [[unlikely]] {
            detail::bad_result_access(error_, location);
        }
    }

    [[nodiscard]] constexpr Error&
    error(const std::source_location& location = std::source_location::current()) & {
        check_error(location);
        return error_;
    }
    [[nodiscard]] constexpr const Error&
    error(const std::source_location& location = std::source_location::current()) const& {
        check_error(location);
        return error_;
    }
    [[nodiscard]] constexpr Error&&
    error(const std::source_location& location = std::source_location::current()) && {
        check_error(location);
        return std::move(error_);
    }
    [[nodiscard]] constexpr const Error&&
    error(const std::source_location& location = std::source_location::current()) const&& {
        check_error(location);
        return std::move(error_);
    }

    // f() -> Result<U>; an error is passed through.
    template <class F>
    constexpr auto and_then(F&& f) const& {
        using R = std::remove_cvref_t<std::invoke_result_t<F>>;
        static_assert(detail::kIsResult<R>, "and_then: the function must return a Result");
        if (has_value_) {
            return std::invoke(std::forward<F>(f));
        }
        return R{kUnexpect, error_};
    }
    template <class F>
    constexpr auto and_then(F&& f) && {
        using R = std::remove_cvref_t<std::invoke_result_t<F>>;
        static_assert(detail::kIsResult<R>, "and_then: the function must return a Result");
        if (has_value_) {
            return std::invoke(std::forward<F>(f));
        }
        return R{kUnexpect, std::move(error_)};
    }

    // f() -> U (possibly void), wrapped into Result<U>; an error is passed through.
    template <class F>
    constexpr auto transform(F&& f) const& {
        return transform_impl(*this, std::forward<F>(f));
    }
    template <class F>
    constexpr auto transform(F&& f) && {
        return transform_impl(std::move(*this), std::forward<F>(f));
    }

    // f(error) -> Status (recovery); success is passed through.
    template <class F>
    constexpr Result or_else(F&& f) const& {
        static_assert(
            std::is_same_v<std::remove_cvref_t<std::invoke_result_t<F, const Error&>>, Result>,
            "or_else: the function must return Status");
        if (has_value_) {
            return {};
        }
        return std::invoke(std::forward<F>(f), error_);
    }
    template <class F>
    constexpr Result or_else(F&& f) && {
        static_assert(std::is_same_v<std::remove_cvref_t<std::invoke_result_t<F, Error&&>>, Result>,
                      "or_else: the function must return Status");
        if (has_value_) {
            return {};
        }
        return std::invoke(std::forward<F>(f), std::move(error_));
    }

    // f(error) -> Error; success is passed through.
    template <class F>
    constexpr Result transform_error(F&& f) const& {
        if (has_value_) {
            return {};
        }
        return Result{kUnexpect, std::invoke(std::forward<F>(f), error_)};
    }
    template <class F>
    constexpr Result transform_error(F&& f) && {
        if (has_value_) {
            return {};
        }
        return Result{kUnexpect, std::invoke(std::forward<F>(f), std::move(error_))};
    }

    // Adds context to an error (see Error::with_context).
    [[nodiscard]] Result with_context(std::string_view what) && {
        if (!has_value_) {
            error_ = std::move(error_).with_context(what);
        }
        return std::move(*this);
    }

    friend constexpr bool operator==(const Result& a, const Result& b) noexcept {
        if (a.has_value_ != b.has_value_) {
            return false;
        }
        return a.has_value_ || a.error_ == b.error_;
    }
    friend constexpr bool operator==(const Result& a, const Error& error) noexcept {
        return !a.has_value_ && a.error_ == error;
    }
    friend constexpr bool operator==(const Result& a, Errc code) noexcept {
        return !a.has_value_ && a.error_ == code;
    }

private:
    constexpr void check_error(const std::source_location& location) const noexcept {
        if (has_value_) [[unlikely]] {
            detail::bad_error_access(location);
        }
    }

    template <class E>
    constexpr void set_error(E&& error) noexcept {
        if (has_value_) {
            std::construct_at(std::addressof(error_), std::forward<E>(error));
            has_value_ = false;
        } else {
            error_ = std::forward<E>(error);
        }
    }

    template <class Self, class F>
    static constexpr auto transform_impl(Self&& self, F&& f) {
        using U = std::remove_cv_t<std::invoke_result_t<F>>;
        if (!self.has_value_) {
            return Result<U>{kUnexpect, std::forward<Self>(self).error_};
        }
        if constexpr (std::is_void_v<U>) {
            std::invoke(std::forward<F>(f));
            return Result<U>{};
        } else {
            return Result<U>{std::in_place, std::invoke(std::forward<F>(f))};
        }
    }

    union {
        Error error_; // NOLINT(readability-identifier-naming)
    };
    detail::WideBool has_value_;
};

} // namespace degitx

// NOLINTBEGIN(bugprone-macro-parentheses): `decl` is a declaration, not an expression.

#define DEGITX_DETAIL_TRY(tmp, ret, ...)                                                           \
    do {                                                                                           \
        auto&& tmp = (__VA_ARGS__);                                                                \
        if (!tmp.has_value()) [[unlikely]] {                                                       \
            ret::degitx::detail::take_error(std::forward<decltype(tmp)>(tmp));                     \
        }                                                                                          \
    } while (false)

#define DEGITX_DETAIL_TRY_ASSIGN(tmp, ret, decl, ...)                                              \
    auto&& tmp = (__VA_ARGS__);                                                                    \
    if (!tmp.has_value()) [[unlikely]] {                                                           \
        ret::degitx::detail::take_error(std::forward<decltype(tmp)>(tmp));                         \
    }                                                                                              \
    decl = *std::forward<decltype(tmp)>(tmp)

#define DEGITX_TRY(...) DEGITX_DETAIL_TRY(DEGITX_UNIQUE_NAME(degitx_try_), return, __VA_ARGS__)
#define DEGITX_TRY_ASSIGN(decl, ...)                                                               \
    DEGITX_DETAIL_TRY_ASSIGN(DEGITX_UNIQUE_NAME(degitx_try_), return, decl, __VA_ARGS__)

#define DEGITX_CO_TRY(...)                                                                         \
    DEGITX_DETAIL_TRY(DEGITX_UNIQUE_NAME(degitx_try_), co_return, __VA_ARGS__)
#define DEGITX_CO_TRY_ASSIGN(decl, ...)                                                            \
    DEGITX_DETAIL_TRY_ASSIGN(DEGITX_UNIQUE_NAME(degitx_try_), co_return, decl, __VA_ARGS__)

// NOLINTEND(bugprone-macro-parentheses)
