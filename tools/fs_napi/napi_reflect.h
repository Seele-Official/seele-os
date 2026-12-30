#pragma once

// Single-header C++26 reflection (`<meta>`) Node-API bridge (`node-addon-api`).
//
// Automates JS <-> C++ marshalling, aggregate DTO export, and static method
// binding using C++ identifiers verbatim:
//   - `Bridge<T>` provides `from(env, val)` and/or `as(arg)` conversions.
//   - Aggregate structs serialize automatically via `nonstatic_data_members_of`.
//   - `export_static<T>(env, target)` exports public `static` methods of `T`,
//     peeling an optional leading `Napi::Env` and translating C++ exceptions
//     (`invalid_argument` -> `TypeError`, `out_of_range` -> `RangeError`).

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <meta>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// Suppress false-positive GCC middle-end warning inside third-party
// `node-addon-api`'s inline `Napi::Error::what()` implementation.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#include <napi.h>
#pragma GCC diagnostic pop

namespace napi_bridge {

template <typename T>
struct Bridge;

struct Arg {
    Napi::Env env;
    Napi::Value value;
    std::string_view name;

    template <typename T>
    [[nodiscard]] std::remove_cvref_t<T> as() const {
        return Bridge<std::remove_cvref_t<T>>::as(*this);
    }

    template <typename... Args>
    [[noreturn]] void type_error(std::format_string<Args...> fmt, Args&&... args) const {
        throw Napi::TypeError::New(
            this->env,
            std::format("{}: {}", this->name, std::format(fmt, std::forward<Args>(args)...)));
    }
};

template <typename T>
[[nodiscard]] Napi::Value from(Napi::Env env, const T& val) {
    return Bridge<std::remove_cvref_t<T>>::from(env, val);
}

[[nodiscard]] inline bool is_detached_array_buffer(Napi::Env env, Napi::ArrayBuffer ab) {
    bool detached = false;
    if(napi_is_detached_arraybuffer(env, ab, &detached) != napi_ok) {
        throw Napi::Error::New(env, "failed to inspect backing ArrayBuffer state");
    }
    return detached;
}

// --- Built-in Bridge<T> specializations ---

template <std::derived_from<Napi::Value> T>
struct Bridge<T> {
    static Napi::Value from(Napi::Env, const T& val) {
        return val;
    }
};

template <>
struct Bridge<bool> {
    static Napi::Value from(Napi::Env env, bool val) {
        return Napi::Boolean::New(env, val);
    }
};

template <typename T>
    requires std::is_arithmetic_v<T>
struct Bridge<T> {
    static Napi::Value from(Napi::Env env, T val) {
        return Napi::Number::New(env, static_cast<double>(val));
    }

    static T as(Arg arg)
        requires std::same_as<T, double>
    {
        if(!arg.value.IsNumber()) {
            arg.type_error("expected number");
        }
        return arg.value.As<Napi::Number>().DoubleValue();
    }
};

template <>
struct Bridge<std::string_view> {
    static Napi::Value from(Napi::Env env, std::string_view val) {
        return Napi::String::New(env, val.data(), val.size());
    }
};

template <>
struct Bridge<std::string> {
    static Napi::Value from(Napi::Env env, const std::string& val) {
        return Bridge<std::string_view>::from(env, val);
    }

    static std::string as(Arg arg) {
        if(!arg.value.IsString()) {
            arg.type_error("expected string");
        }
        std::string out = arg.value.As<Napi::String>().Utf8Value();
        if(out.contains('\0')) {
            arg.type_error("string must not contain NUL bytes");
        }
        return out;
    }
};

template <>
struct Bridge<Napi::Uint8Array> {
    static Napi::Value from(Napi::Env, const Napi::Uint8Array& val) {
        return val;
    }

    static Napi::Uint8Array as(Arg arg) {
        if(!arg.value.IsTypedArray() ||
           arg.value.As<Napi::TypedArray>().TypedArrayType() != napi_uint8_array) {
            arg.type_error("expected Buffer or Uint8Array");
        }
        auto u8 = arg.value.As<Napi::Uint8Array>();
        if(is_detached_array_buffer(arg.env, u8.ArrayBuffer())) {
            arg.type_error("backing ArrayBuffer is detached");
        }
        return u8;
    }
};

template <typename B>
    requires std::same_as<std::remove_const_t<B>, std::byte>
struct Bridge<std::span<B>> {
    static Napi::Value from(Napi::Env env, std::span<const std::byte> bytes) {
        if(bytes.empty()) {
            return Napi::Buffer<uint8_t>::New(env, 0);
        }
        return Napi::Buffer<uint8_t>::Copy(env,
                                           reinterpret_cast<const uint8_t*>(bytes.data()),
                                           bytes.size());
    }

    static std::span<B> as(Arg arg) {
        auto u8 = arg.as<Napi::Uint8Array>();
        if(u8.ElementLength() == 0) {
            return {};
        }
        return {reinterpret_cast<B*>(u8.Data()), u8.ElementLength()};
    }
};

template <>
struct Bridge<std::vector<std::byte>> {
    static Napi::Value from(Napi::Env env, const std::vector<std::byte>& bytes) {
        return Bridge<std::span<const std::byte>>::from(env, bytes);
    }
};

template <typename T>
struct Bridge<std::vector<T>> {
    static Napi::Value from(Napi::Env env, const std::vector<T>& items) {
        Napi::Array out = Napi::Array::New(env, items.size());
        for(const auto& [i, item]: std::views::enumerate(items)) {
            out.Set(static_cast<uint32_t>(i), napi_bridge::from(env, item));
        }
        return out;
    }
};

template <typename T>
struct Bridge<std::optional<T>> {
    static std::optional<T> as(Arg arg) {
        if(arg.value.IsEmpty() || arg.value.IsUndefined() || arg.value.IsNull()) {
            return std::nullopt;
        }
        return arg.as<T>();
    }
};

// Reflected aggregate struct -> JS plain object.
template <typename T>
    requires (std::is_aggregate_v<T> && std::is_class_v<T>)
struct Bridge<T> {
    static Napi::Value from(Napi::Env env, const T& val) {
        Napi::Object obj = Napi::Object::New(env);
        static constexpr auto members = std::define_static_array(
            std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()));
        template for(constexpr std::meta::info m: members) {
            obj.Set(std::define_static_string(std::meta::identifier_of(m)),
                    napi_bridge::from(env, val.[:m:]));
        }
        return obj;
    }
};

// --- Reflected static function exporter ---

namespace detail {

[[nodiscard]] consteval const char* name_of(std::meta::info entity) {
    return std::define_static_string(std::meta::identifier_of(entity));
}

template <typename R, typename... Params>
struct Sig {};

template <typename S>
struct PeelEnv;

template <typename R, typename... Params>
struct PeelEnv<Sig<R, Params...>> {
    static constexpr bool HAS_ENV = false;
    using JsSig = R(Params...);
};

template <typename R, typename First, typename... Rest>
    requires std::same_as<std::remove_cvref_t<First>, Napi::Env>
struct PeelEnv<Sig<R, First, Rest...>> {
    static constexpr bool HAS_ENV = true;
    using JsSig = R(Rest...);
};

template <std::meta::info Fn>
[[nodiscard]] consteval std::meta::info reflect_sig() {
    constexpr auto params = std::define_static_array(std::meta::parameters_of(Fn));
    if constexpr(!params.empty()) {
        static_assert(!std::meta::is_explicit_object_parameter(params[0]),
                      "napi_bridge: explicit object parameters are not supported");
    }
    [[maybe_unused]] constexpr auto [... I] = std::make_index_sequence<params.size()>{};
    return ^^Sig<typename[:std::meta::return_type_of(Fn):], typename[:std::meta::type_of(
                                                                          params[I]):]...>;
}

template <typename Fn>
Napi::Value catch_js_error(Napi::Env env, Fn&& fn) noexcept {
    try {
        return std::forward<Fn>(fn)();
    } catch(const Napi::Error& err) {
        err.ThrowAsJavaScriptException();
        return env.Undefined();
    } catch(const std::invalid_argument& err) {
        Napi::TypeError::New(env, err.what()).ThrowAsJavaScriptException();
        return env.Undefined();
    } catch(const std::out_of_range& err) {
        Napi::RangeError::New(env, err.what()).ThrowAsJavaScriptException();
        return env.Undefined();
    } catch(const std::exception& err) {
        Napi::Error::New(env, err.what()).ThrowAsJavaScriptException();
        return env.Undefined();
    }
}

template <std::meta::info Fn, typename JsSig>
struct JsCall;

template <std::meta::info Fn, typename R, typename... Args>
struct JsCall<Fn, R(Args...)> {
    static_assert((!std::same_as<std::remove_cvref_t<Args>, Napi::Env> && ...),
                  "napi_bridge: Napi::Env is only allowed as the first parameter");
    static_assert((!(std::is_lvalue_reference_v<Args> &&
                     !std::is_const_v<std::remove_reference_t<Args>>) &&
                   ...),
                  "napi_bridge: JS parameters cannot be mutable lvalue references");

    static constexpr std::size_t ARITY = sizeof...(Args);
    static constexpr auto ALL_PARAMS = std::define_static_array(std::meta::parameters_of(Fn));
    static constexpr std::size_t JS_OFFSET = ALL_PARAMS.size() - ARITY;

    template <std::size_t I>
    [[nodiscard]] static consteval std::string_view param_name() {
        constexpr std::meta::info p = ALL_PARAMS[JS_OFFSET + I];
        static_assert(std::meta::has_identifier(p),
                      "napi_bridge: exported JS parameters must be named");
        return name_of(p);
    }

    template <typename Invoker>
    static Napi::Value invoke(const Napi::CallbackInfo& cb, Invoker&& invoker) {
        const Napi::Env env = cb.Env();
        if(cb.Length() > ARITY) {
            throw Napi::TypeError::New(env,
                                       std::format("{}: expected at most {} args, got {}",
                                                   name_of(Fn),
                                                   ARITY,
                                                   cb.Length()));
        }

        [[maybe_unused]] constexpr auto [... I] = std::make_index_sequence<ARITY>{};
        if constexpr(std::is_void_v<R>) {
            std::invoke(std::forward<Invoker>(invoker),
                        Arg{env, cb[I], param_name<I>()}.as<Args>()...);
            return env.Undefined();
        } else {
            return napi_bridge::from(env,
                                     std::invoke(std::forward<Invoker>(invoker),
                                                 Arg{env, cb[I], param_name<I>()}.as<Args>()...));
        }
    }
};

}  // namespace detail

template <std::meta::info Fn>
[[nodiscard]] Napi::Function make_function(Napi::Env env) {
    static_assert(std::meta::is_function(Fn) &&
                      (!std::meta::is_class_member(Fn) || std::meta::is_static_member(Fn)),
                  "make_function: expected a free or static member function");

    using Peeled = detail::PeelEnv<typename[:detail::reflect_sig<Fn>():]>;
    using Call = detail::JsCall<Fn, typename Peeled::JsSig>;

    return Napi::Function::New(
        env,
        [](const Napi::CallbackInfo& cb) -> Napi::Value {
            return detail::catch_js_error(cb.Env(), [&] {
                return Call::invoke(cb, [&](auto&&... args) -> decltype(auto) {
                    if constexpr(Peeled::HAS_ENV) {
                        return [:Fn:](cb.Env(), std::forward<decltype(args)>(args)...);
                    } else {
                        return [:Fn:](std::forward<decltype(args)>(args)...);
                    }
                });
            });
        },
        detail::name_of(Fn));
}

template <typename T>
void export_static(Napi::Env env, Napi::Object target) {
    static constexpr auto methods = std::define_static_array(
        std::meta::members_of(^^T, std::meta::access_context::current()) |
        std::views::filter([](std::meta::info m) {
            return std::meta::is_function(m) && std::meta::is_static_member(m) &&
                   !std::meta::is_operator_function(m) && std::meta::has_identifier(m);
        }) |
        std::ranges::to<std::vector>());
    static_assert(!methods.empty(), "export_static: class has no static methods");

    template for(constexpr std::meta::info fn: methods) {
        target.Set(detail::name_of(fn), make_function<fn>(env));
    }
}

}  // namespace napi_bridge
