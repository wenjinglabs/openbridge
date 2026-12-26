#ifdef __ANDROID__
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__
#include <android/log.h>
#endif
#include "runtime_internal.hpp"
#include "varargs.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace ob::runtime {
namespace {
using View = std::string_view;
constexpr U64 unlimited = ~U64(0);
constexpr unsigned max_precision = 1024;

View string_at(Machine& s, U64 address, U64 limit = unlimited) {
    const auto bytes = read_cstring(s, address, limit);
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// snprintf counts the complete rendering including bytes that do not fit.
// No temporary allocation depends on the caller's claimed destination size.
struct Output {
    Machine& s;
    U64 limit;
    U64 length{};
    std::string data;

    bool reserve(U64 n) {
        if (s.fault != Fault::None || !charge(s, n)) return false;
        if (n > U64(INT32_MAX) - length || std::min(limit, length + n) > GuestHeap::limit) {
            fail(s, Fault::Runtime, s.pc);
            return false;
        }
        length += n;
        return true;
    }
    void append(View text) {
        if (text.empty() || !reserve(text.size())) return;
        data.append(text.substr(0, limit - data.size()));
    }
    void repeat(char c, U64 count) {
        if (count && reserve(count)) data.append(std::min(count, limit - data.size()), c);
    }
};

struct Field {
    bool left{}, zero{}, plus{}, space{}, alternate{};
    int width{}, precision{-1};
    unsigned bits{32};
    char code{};

    void print(Output& out, View prefix, View body, U64 leading = 0, bool numeric = false) const {
        const U64 bytes = prefix.size() + body.size() + leading;
        const U64 pad = U64(width) > bytes ? U64(width) - bytes : 0;
        const bool zeros = numeric && zero && !left;
        if (!left && !zeros) out.repeat(' ', pad);
        out.append(prefix);
        out.repeat('0', leading + (zeros ? pad : 0));
        out.append(body);
        if (left) out.repeat(' ', pad);
    }
    View sign(bool negative) const {
        return negative ? "-" : plus ? "+" : space ? " " : "";
    }
    void integer(Output& out, U64 value) const {
        const bool is_signed = code == 'i' || code == 'd';
        const bool pointer = code == 'p';
        const int radix = code == 'o' ? 8 : code == 'x' || code == 'X' || pointer ? 16 : 10;
        const auto mask = bits == 64 || pointer ? unlimited : (U64(1) << bits) - 1;
        value &= mask;
        const bool negative = is_signed && (value & (U64(1) << (bits - 1)));
        if (negative) value = (0 - value) & mask;
        char digits[32];
        auto end = std::to_chars(digits, digits + sizeof(digits), value, radix).ptr;
        if (code == 'X') for (auto p = digits; p != end; ++p)
            if (*p >= 'a' && *p <= 'f') *p -= 'a' - 'A';
        if (precision == 0 && !value) end = digits;
        const auto size = int(end - digits);
        U64 zeros = precision > size ? precision - size : 0;
        View prefix;
        if (is_signed) prefix = sign(negative);
        else if (pointer || (alternate && radix == 16 && value)) prefix = code == 'X' ? "0X" : "0x";
        // Bionic renders %#.0o with zero as an empty field.
        else if (alternate && radix == 8 && !zeros && value) zeros = 1;
        print(out, prefix, View(digits, size), zeros, precision < 0);
    }
    void floating(Output& out, double value) const {
        // Only a validated conversion letter and fixed flags can enter the
        // native format. All operands have known types. Never use a guest
        // format string, va_list or pointer with host printf.
        auto& s = out.s;
        if (precision > int(max_precision)) return fail(s, Fault::Runtime, s.pc);
        char spec[8] = {'%'};
        auto p = spec + 1;
        if (alternate) *p++ = '#';
        if (precision >= 0) { *p++ = '.'; *p++ = '*'; }
        *p = code;
        char buf[max_precision + 340];
        const auto magnitude = std::fabs(value);
        const int n = precision < 0 ? std::snprintf(buf, sizeof(buf), spec, magnitude)
                                    : std::snprintf(buf, sizeof(buf), spec, precision, magnitude);
        if (n < 0 || U64(n) >= sizeof(buf)) return fail(s, Fault::Runtime, s.pc);
        View body(buf, n);
        const auto prefix = sign(std::signbit(value));
        if (body.starts_with("0x") || body.starts_with("0X"))
            print(out, std::string(prefix).append(body.substr(0, 2)), body.substr(2), 0, true);
        else print(out, prefix, body, 0, std::isfinite(value));
    }
};

bool consume(View& input, char token) {
    if (!input.starts_with(token)) return false;
    input.remove_prefix(1);
    return true;
}

bool amount(View& input, VarArgs& args, int& result) {
    if (consume(input, '*')) {
        result = std::bit_cast<std::int32_t>(Word(args.fetch()));
        return true;
    }
    result = 0;
    if (input.empty() || input.front() < '0' || input.front() > '9') return true;
    const auto number = std::from_chars(input.data(), input.data() + input.size(), result);
    if (number.ec != std::errc{}) return false;
    input.remove_prefix(number.ptr - input.data());
    return true;
}

bool parse_field(View& input, VarArgs& args, Field& f) {
    for (;;) {
        if (consume(input, '-')) f.left = true;
        else if (consume(input, '+')) f.plus = true;
        else if (consume(input, ' ')) f.space = true;
        else if (consume(input, '0')) f.zero = true;
        else if (consume(input, '#')) f.alternate = true;
        else break;
    }
    if (!amount(input, args, f.width) || f.width == INT32_MIN) return false;
    if (f.width < 0) { f.width = -f.width; f.left = true; }
    if (consume(input, '.') && !amount(input, args, f.precision)) return false;
    if (consume(input, 'h')) f.bits = consume(input, 'h') ? 8 : 16;
    else if (consume(input, 'l')) { f.bits = 64; consume(input, 'l'); }
    else if (consume(input, 'j') || consume(input, 'z') || consume(input, 't')) f.bits = 64;
    if (input.empty()) return false;
    f.code = input.front();
    input.remove_prefix(1);
    return true;
}

void render(Output& out, U64 address, unsigned first, bool list) {
    auto& s = out.s;
    View format = string_at(s, address);
    if (s.fault != Fault::None) return;
    try {
        VarArgs args(s, list ? ArgForm::List : ArgForm::Direct, first);
        while (!format.empty() && s.fault == Fault::None) {
            const auto at = format.find('%');
            out.append(format.substr(0, at));
            if (at == View::npos || s.fault != Fault::None) return;
            format.remove_prefix(at + 1);
            if (consume(format, '%')) { out.append("%"); continue; }
            Field field;
            if (!parse_field(format, args, field)) return fail(s, Fault::Runtime, address);
            switch (field.code) {
                case 'c': {
                    if (field.bits != 32) return fail(s, Fault::Runtime, address);
                    const char c = char(args.fetch());
                    field.print(out, {}, View(&c, 1));
                    break;
                }
                case 's': {
                    if (field.bits != 32) return fail(s, Fault::Runtime, address);
                    const auto p = args.fetch();
                    const auto limit = field.precision < 0 ? unlimited : U64(field.precision);
                    const View str = p ? string_at(s, p, limit) : View("(null)").substr(0, limit);
                    if (s.fault != Fault::None) return;
                    field.print(out, {}, str);
                    break;
                }
                case 'i': case 'd': case 'u': case 'x': case 'X': case 'o': case 'p':
                    field.integer(out, args.fetch());
                    break;
                case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
                    field.floating(out, std::bit_cast<double>(args.fetch(true)));
                    break;
                case 'n': return fail(s, Fault::Fortify, address);
                default: return fail(s, Fault::Runtime, address);
            }
        }
    } catch (const AbiError&) {
        fail(s, Fault::Read, list ? s.x[first] : s.sp);
    }
}
} // namespace

void format_service(Machine& s, Service service, Bounds bounds) {
    const bool bounded = service == Service::Snprintf || service == Service::Vsnprintf;
    const bool list = service == Service::Vsnprintf || service == Service::Vsprintf;
    const bool checked = bounds == Bounds::Object;
    const unsigned fmt = 1 + unsigned(bounded) + 2 * unsigned(checked);
    const U64 dst = s.x[0], capacity = checked ? s.x[fmt - 1] : unlimited;
    const U64 size = bounded ? s.x[1] : capacity;
    if (size > capacity) return fail(s, Fault::Fortify, dst);
    Output output{s, size ? size - 1 : 0, 0, {}};
    render(output, s.x[fmt], fmt + 1, list);
    if (s.fault != Fault::None) return;
    if (!bounded && output.length >= capacity) return fail(s, Fault::Fortify, dst);
    if (size) {
        const auto data = s.write(dst, output.data.size() + 1);
        if (data.empty()) return fail(s, Fault::Write, dst);
        if (!output.data.empty()) std::memcpy(data.data(), output.data.data(), output.data.size());
        data.back() = 0;
    }
    s.x[0] = output.length;
}

void log_service(Machine& s, Service service, bool native) {
    const bool buffered = service == Service::LogBufferPrint || service == Service::LogBufferWrite;
    const bool query = service == Service::Loggable || service == Service::LoggableLength;
    const unsigned first = buffered ? 1 : 0;
    const int priority = int(Word(s.x[first]));
    const auto tag_address = s.x[first + 1];
    const bool sized = service == Service::LoggableLength;
    const auto tag = tag_address ? string_at(s, tag_address, sized ? s.x[2] : unlimited) : View{};
    if (s.fault != Fault::None) return;
    const int fallback = query ? int(Word(s.x[sized ? 3 : 2])) : 2; // ANDROID_LOG_VERBOSE
    bool enabled = priority >= fallback;
#ifdef __ANDROID__
    if (__builtin_available(android 30, *)) {
        enabled = __android_log_is_loggable_len(priority, tag_address ? tag.data() : nullptr,
                                                 tag.size(), fallback) != 0;
    }
#else
    (void)native;
    (void)tag;
#endif
    if (query) { s.x[0] = enabled; return; }
    if (!enabled) { s.x[0] = ~Word(0); return; } // -EPERM
    const auto text = s.x[first + 2];
    Output output{s, 1023, 0, {}};
    if (service == Service::LogWrite || service == Service::LogBufferWrite) {
        const auto raw = string_at(s, text);
        if (s.fault == Fault::None) output.data.assign(raw);
    } else {
        render(output, text, first + 3, service == Service::LogVprint);
    }
    if (s.fault != Fault::None) return;
#ifdef __ANDROID__
    // Verification runs the interpreter before the JIT. Only the latter
    // publishes a record. Send final text, not a guest format or va_list.
    if (native) {
        const std::string label(tag);
        const int buffer = buffered ? int(Word(s.x[0])) : LOG_ID_MAIN;
        s.x[0] = Word(__android_log_buf_write(buffer, priority, tag_address ? label.c_str() : nullptr,
                                              output.data.c_str()));
        return;
    }
#endif
    s.x[0] = 1;
}
} // namespace ob::runtime
