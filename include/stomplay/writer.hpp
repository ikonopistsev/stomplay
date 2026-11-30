// Генераторы кадров в наши буферы. Буфер это любой тип с char* reserve(size) и commit(size), например infinitypipe::batch_out:
// кадр собирается сразу на месте, без промежуточной памяти. Значения заголовков экранируются, кроме CONNECT и CONNECTED:
// там по STOMP 1.2 экранирования нет. Большое тело пишет не генератор: write_head отдаёт шапку, остальное идёт трубой.
//
// Кадры из полей с известными именами пишутся так: команда, каждая строка заголовка с переводом строки в начале
// («\nимя:значение», начало строки — header::имя.line()), затем «\n\n», тело и ноль. Имена заголовков литералами здесь
// не пишутся: только константы header::..., начала служебных кадров собраны из них при компиляции (detail::joined).
#pragma once

#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include "stomplay/header.hpp"

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace stomplay {

inline char* put(char* to, std::string_view text) noexcept
{
    // У пустого представления адрес может быть нулевым, а memcpy нулевой адрес не разрешён даже при длине 0.
    if (text.empty())
        return to;
    std::memcpy(to, text.data(), text.size());
    return to + text.size();
}

inline char* put_hex(char* to, std::uint64_t value) noexcept
{
    static constexpr char digits[] = "0123456789abcdef";
    const int n = value ? (67 - __builtin_clzll(value)) / 4 : 1;
    for (int i = n - 1; i >= 0; --i, value >>= 4)
        to[i] = digits[value & 15];
    return to + n;
}

// Десятичная запись, до 20 цифр. Число цифр известно заранее, поэтому цифры пишутся сразу на место, с конца,
// по две за шаг: вдвое меньше делений и без разворота через временный буфер.
inline char* put_dec(char* to, std::uint64_t value) noexcept
{
    static constexpr char pairs[] =
        "00010203040506070809101112131415161718192021222324252627282930313233343536373839"
        "40414243444546474849505152535455565758596061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    static constexpr std::uint64_t pow10[] = {1ull, 10ull, 100ull, 1000ull, 10000ull, 100000ull, 1000000ull, 10000000ull,
        100000000ull, 1000000000ull, 10000000000ull, 100000000000ull, 1000000000000ull, 10000000000000ull,
        100000000000000ull, 1000000000000000ull, 10000000000000000ull, 100000000000000000ull, 1000000000000000000ull,
        10000000000000000000ull};
    if (value < 10)
    {
        *to = static_cast<char>('0' + value);
        return to + 1;
    }
    // Оценка по старшему биту (1233 / 4096 ≈ lg 2) с поправкой по таблице степеней десяти.
    auto n = static_cast<unsigned>((64 - __builtin_clzll(value)) * 1233) >> 12;
    n += value >= pow10[n];
    char* p = to + n;
    while (value >= 100)
    {
        const auto pair = value % 100;
        value /= 100;
        p -= 2;
        std::memcpy(p, pairs + pair * 2, 2);
    }
    if (value >= 10)
        std::memcpy(p - 2, pairs + value * 2, 2);
    else
        p[-1] = static_cast<char>('0' + value);
    return to + n;
}

namespace detail {

// Ненулевой результат, если в слове есть байт b.
constexpr std::uint64_t has_byte(std::uint64_t word, unsigned char b) noexcept
{
    const std::uint64_t x = word ^ (0x0101010101010101ull * b);
    return (x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull;
}

constexpr std::uint64_t escape_bits(std::uint64_t word) noexcept
{
    return has_byte(word, '\\') | has_byte(word, '\n') | has_byte(word, '\r') | has_byte(word, ':');
}

// Есть ли в тексте байт, который надо экранировать. Заголовки короткие, поэтому на строку уходит один-два шага
// без цикла по байтам: последний блок берётся с перекрытием, а строка короче блока собирается из двух половин.
#if defined(__SSE2__)
inline bool needs_escape(std::string_view text) noexcept
{
    const char* s = text.data();
    const auto n = text.size();
    const auto hits = [](__m128i block) noexcept {
        return _mm_or_si128(
            _mm_or_si128(_mm_cmpeq_epi8(block, _mm_set1_epi8('\n')), _mm_cmpeq_epi8(block, _mm_set1_epi8('\r'))),
            _mm_or_si128(_mm_cmpeq_epi8(block, _mm_set1_epi8(':')), _mm_cmpeq_epi8(block, _mm_set1_epi8('\\'))));
    };
    if (n >= 16)
    {
        auto found = hits(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + n - 16)));
        for (std::size_t i = 0; i + 16 < n; i += 16)
            found = _mm_or_si128(found, hits(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i))));
        return _mm_movemask_epi8(found) != 0;
    }
    if (n >= 8)
    {
        const auto low = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s));
        const auto high = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s + n - 8));
        return _mm_movemask_epi8(hits(_mm_unpacklo_epi64(low, high))) != 0;
    }
    if (n >= 4)
    {
        // Старшие байты регистра нулевые: ноль экранировать не надо.
        std::uint32_t low;
        std::uint32_t high;
        std::memcpy(&low, s, 4);
        std::memcpy(&high, s + n - 4, 4);
        return _mm_movemask_epi8(hits(_mm_cvtsi64_si128(static_cast<long long>(low | (std::uint64_t{high} << 32))))) != 0;
    }
    for (std::size_t i = 0; i != n; ++i)
    {
        const char c = s[i];
        if (c == '\\' || c == '\n' || c == '\r' || c == ':')
            return true;
    }
    return false;
}
#else
inline bool needs_escape(std::string_view text) noexcept
{
    const char* s = text.data();
    const auto n = text.size();
    if (n >= 8)
    {
        std::uint64_t bits = 0;
        std::uint64_t word;
        for (std::size_t i = 0; i + 8 <= n; i += 8)
        {
            std::memcpy(&word, s + i, 8);
            bits |= escape_bits(word);
        }
        std::memcpy(&word, s + n - 8, 8);
        return (bits | escape_bits(word)) != 0;
    }
    for (std::size_t i = 0; i != n; ++i)
    {
        const char c = s[i];
        if (c == '\\' || c == '\n' || c == '\r' || c == ':')
            return true;
    }
    return false;
}
#endif

} // namespace detail

// Экранирование обратной косой, перевода строки, возврата каретки и двоеточия. Обычно экранировать нечего: это
// выясняется быстрой проверкой, и текст копируется целиком. Иначе обычные байты копируются кусками между
// спецсимволами (приём из stomperd-rpc-mt/parser-simd/escaping.hpp: append_escaped).
inline char* put_escaped(char* to, std::string_view text) noexcept
{
    if (!detail::needs_escape(text)) [[likely]]
        return put(to, text);
    std::size_t start = 0;
    for (std::size_t i = 0; i != text.size(); ++i)
    {
        char code;
        switch (text[i])
        {
        case '\\': code = '\\'; break;
        case '\n': code = 'n'; break;
        case '\r': code = 'r'; break;
        case ':': code = 'c'; break;
        default: continue;
        }
        to = put(to, text.substr(start, i - start));
        *to++ = '\\';
        *to++ = code;
        start = i + 1;
    }
    return put(to, text.substr(start));
}

// Значение в том виде, в каком оно лежит на проводе.
inline std::string wire_text(std::string_view text, bool decoded)
{
    if (!decoded)
        return std::string(text);
    std::string rc(text.size() * 2, '\0');
    rc.resize(static_cast<std::size_t>(put_escaped(rc.data(), text) - rc.data()));
    return rc;
}

struct field
{
    std::string_view key;
    std::string_view val;
};

// Как записать заголовки: значения от приложения или уже в проводном виде.
enum class escaping { on, off };

namespace detail {

// Объявлена без определения: вызов при вычислении во время компиляции останавливает сборку.
void joined_too_long();

// Постоянная строка, собранная при компиляции из частей: команды и констант header::.
struct joined
{
    char data[128]{};
    std::size_t size{};

    consteval joined(std::initializer_list<std::string_view> parts)
    {
        for (const auto part : parts)
        {
            if (part.size() > sizeof data - size)
                joined_too_long();
            for (const char c : part)
                data[size++] = c;
        }
    }

    constexpr std::string_view view() const noexcept
    {
        return {data, size};
    }
};

// Конец шапки: пустая строка; у кадра без тела следом ноль.
inline constexpr std::string_view head_end("\n\n\0", 3);

// Начала служебных кадров.
inline constexpr joined connected_head{"CONNECTED", header::version.line(), "1.2", header::server.line(), "stompd",
    header::heart_beat.line(), "0,0", header::session.line(), "0x"};
inline constexpr joined receipt_head{"RECEIPT", header::receipt_id.line()};
inline constexpr joined error_head{"ERROR", header::message.line()};
inline constexpr joined send_head{"SEND", header::destination.line()};
inline constexpr joined message_head{"MESSAGE", header::subscription.line()};
// Конец кадра, о котором клиенту явно сказано, что тела нет.
inline constexpr joined empty_body_end{header::content_length.line(), "0", head_end};

// «content-length:» для записи с переводом строки в конце (заголовки списком и перекладка).
inline constexpr std::string_view content_length_key = header::content_length.line().substr(1);
// Длинное десятичное значение content-length и переводы строк.
inline constexpr std::size_t content_length_bound = content_length_key.size() + 20 + 1;

inline std::size_t head_bound(std::string_view cmd, std::initializer_list<field> headers) noexcept
{
    std::size_t rc = cmd.size() + 1 + content_length_bound + 1;
    for (const auto& h : headers)
        rc += 2 * (h.key.size() + h.val.size()) + 2;
    return rc;
}

// CONNECT и CONNECTED идут без экранирования заголовков (STOMP 1.2): так их читает и stomptalk.
constexpr bool raw_command(std::string_view cmd) noexcept
{
    return name_is(cmd, "CONNECT") || name_is(cmd, "CONNECTED");
}

inline char* put_head(char* p, std::string_view cmd, std::initializer_list<field> headers, escaping mode) noexcept
{
    if (raw_command(cmd)) [[unlikely]]
        mode = escaping::off;
    p = put(p, cmd);
    *p++ = '\n';
    for (const auto& h : headers)
    {
        // Пустой заголовок не пишем: так проще задавать необязательные поля.
        if (h.val.empty())
            continue;
        if (mode == escaping::on)
        {
            p = put_escaped(p, h.key);
            *p++ = ':';
            p = put_escaped(p, h.val);
        }
        else
        {
            p = put(p, h.key);
            *p++ = ':';
            p = put(p, h.val);
        }
        *p++ = '\n';
    }
    return p;
}

inline char* put_content_length(char* p, std::uint64_t size) noexcept
{
    p = put(p, content_length_key);
    p = put_dec(p, size);
    *p++ = '\n';
    return p;
}

// То же строкой с переводом строки в начале: «\ncontent-length:N».
inline char* put_content_line(char* p, std::uint64_t size) noexcept
{
    return put_dec(put(p, header::content_length.line()), size);
}

// Заголовки читателя в проводном виде, кроме content-length и тех, что отсекает skip. Подряд лежащие во входном
// буфере строки «key:val\n» копируются одним блоком: блок растёт, только если следующий ключ начинается сразу за
// переводом строки LF после предыдущего значения. Разорванные, раскодированные, после CRLF и после отсечённого —
// по одному. Результат побайтно тот же, что при записи по одному. Читатель, у чьих заголовков нет поля wire, пишется
// по одному. Поле wire обещает: ключ и значение лежат в одном буфере с соседними заголовками, и байт сразу за значением
// доступен для чтения.
//
// raw_out: кадр-получатель идёт без экранирования (CONNECT, CONNECTED). Режим источника даёт reader.raw_headers().
// Если режимы разные, значения перекодируются: буквальные экранируются, раскодированные пишутся как есть.
template<class Reader, class Skip>
char* put_wire_headers(char* p, const Reader& reader, Skip& skip, bool raw_out = false)
{
    bool raw_in = false;
    if constexpr (requires { reader.raw_headers(); })
        raw_in = reader.raw_headers();
    // Буквальные значения в кадр с экранированием: блоком копировать нельзя, каждое значение экранируется.
    // Обход один на все режимы: второй обход со своим вызовом skip мешает компилятору встроить его в обычный путь
    // (проверено замером на брокере: минус 1,5–2,8 % на SEND).
    const bool recode = raw_in && !raw_out;
    const char* run = nullptr;
    const char* run_end = nullptr;
    const auto flush = [&] {
        if (!run)
            return;
        p = put(p, {run, static_cast<std::size_t>(run_end - run)});
        *p++ = '\n';
        run = nullptr;
    };
    reader.each_header([&](const auto& h) {
        if (name_is(h.key, header::content_length) || skip(h.key))
            return;
        bool wire = false;
        if constexpr (requires { h.wire; })
            wire = h.wire && !recode;
        if (!wire)
        {
            flush();
            // В кадр без экранирования раскодированный текст идёт как есть.
            const bool escape = recode || (h.decoded && !raw_out);
            p = escape ? put_escaped(p, h.key) : put(p, h.key);
            *p++ = ':';
            p = escape ? put_escaped(p, h.val) : put(p, h.val);
            *p++ = '\n';
            return;
        }
        if (run && h.key.data() == run_end + 1 && *run_end == '\n')
        {
            run_end = h.val.data() + h.val.size();
            return;
        }
        flush();
        run = h.key.data();
        run_end = h.val.data() + h.val.size();
    });
    flush();
    return p;
}

template<class Reader, class Skip>
char* forward_head(char* p, std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip& skip,
    std::uint64_t body_size)
{
    p = put_head(p, cmd, extra, escaping::on);
    p = put_wire_headers(p, reader, skip, raw_command(cmd));
    p = put_content_length(p, body_size);
    *p++ = '\n';
    return p;
}

} // namespace detail

// Буфер записи поверх своей строки: шапка большого кадра для batch_out::add_frame и любые кадры вне batch_out.
// Память строки переиспользуется между кадрами: clear() её не отдаёт.
struct string_out
{
    std::string data{};

    char* reserve(std::size_t size)
    {
        at_ = data.size();
        // Сумма не должна переполниться: иначе строка стала бы короче обещанного места.
        if (size > data.max_size() - at_) [[unlikely]]
            throw std::length_error("stomplay::string_out::reserve");
        reserved_ = size;
        data.resize(at_ + size);
        return data.data() + at_;
    }

    void commit(std::size_t size)
    {
        assert(size <= reserved_);
        data.resize(at_ + size);
        reserved_ = 0;
    }

    void clear() noexcept
    {
        data.clear();
    }

private:
    std::size_t at_{};
    std::size_t reserved_{};
};

// Заголовки приложения из принятого кадра в проводном виде: место — app_headers_bound, запись — put_app_headers.
// content-length не пишется никогда, skip(ключ) отсекает служебные. Общая часть SEND брокера и forward клиента.
// Только для переноса в SEND и MESSAGE: значения CONNECT и CONNECTED парсер не раскодирует, а здесь они были бы
// экранированы, как обычные.
template<class Reader>
std::size_t app_headers_bound(const Reader& reader) noexcept
{
    return reader.header_bound();
}

template<class Reader, class Skip>
char* put_app_headers(char* to, const Reader& reader, Skip&& skip)
{
    return detail::put_wire_headers(to, reader, skip);
}

// Дописывает к команде одну строку заголовка с динамическими именем и значением.
// Завершение шапки и тело пишет вызывающий. Для CONNECT/CONNECTED он передаёт
// допустимый буквальный заголовок и escaping::off. Пустое значение пишется явно.
template<class Out>
void write_header(Out& out, std::string_view key, std::string_view value, escaping mode = escaping::on)
{
    if (key.empty() || key.find('\0') != key.npos || value.find('\0') != value.npos)
        throw std::invalid_argument("invalid STOMP header");
    constexpr auto max_text = (std::numeric_limits<std::size_t>::max() - 2) / 2;
    if (key.size() > max_text || value.size() > max_text - key.size())
        throw std::length_error("STOMP header too large");
    const auto text_size = key.size() + value.size();
    auto* start = out.reserve(2 + (mode == escaping::on ? 2 * text_size : text_size));
    *start = '\n';
    auto* p = mode == escaping::on ? put_escaped(start + 1, key) : put(start + 1, key);
    *p++ = ':';
    p = mode == escaping::on ? put_escaped(p, value) : put(p, value);
    out.commit(static_cast<std::size_t>(p - start));
}

// Кадр целиком. Тело не пустое: добавляется content-length, поэтому внутри могут быть нули.
template<class Out>
void write_frame(Out& out, std::string_view cmd, std::initializer_list<field> headers, std::string_view body = {},
    escaping mode = escaping::on)
{
    auto* start = out.reserve(detail::head_bound(cmd, headers) + body.size() + 1);
    auto* p = detail::put_head(start, cmd, headers, mode);
    if (!body.empty())
        p = detail::put_content_length(p, body.size());
    *p++ = '\n';
    if (!body.empty())
        p = put(p, body);
    *p++ = '\0';
    out.commit(static_cast<std::size_t>(p - start));
}

// Только шапка большого кадра: дальше body_size байт тела и завершающий ноль идут отдельно, например трубой.
template<class Out>
void write_head(Out& out, std::string_view cmd, std::initializer_list<field> headers, std::uint64_t body_size,
    escaping mode = escaping::on)
{
    auto* start = out.reserve(detail::head_bound(cmd, headers));
    auto* p = detail::put_head(start, cmd, headers, mode);
    p = detail::put_content_length(p, body_size);
    *p++ = '\n';
    out.commit(static_cast<std::size_t>(p - start));
}

// ---- поля с именами, известными при сборке ----
//
// Вторая форма write_frame: поля идут аргументами, а не списком. Поле — именованный заголовок из header.hpp
// (header::destination(адрес)) либо hdr("имя", значение) для имени вне списка; виды значений описаны там же.
// Имя копируется как постоянная известной длины, число пишется сразу на место.
// Последним аргументом может идти тело: with_body(text) дописывает content-length (если тело не пусто), тело и
// завершающий ноль; with_sized_body(text) пишет content-length всегда; with_length(n) пишет только шапку большого кадра,
// а тело и ноль уйдут отдельно, например трубой. Размер кадра считается один раз, место берётся одним reserve.

struct with_body
{
    std::string_view body;

    constexpr explicit with_body(std::string_view text) noexcept
        : body(text)
    {}
};

struct with_sized_body
{
    std::string_view body;

    constexpr explicit with_sized_body(std::string_view text) noexcept
        : body(text)
    {}
};

struct with_length
{
    std::uint64_t size;

    constexpr explicit with_length(std::uint64_t body_size) noexcept
        : size(body_size)
    {}
};

namespace detail {

template<class T>
inline constexpr bool is_tail = false;
template<>
inline constexpr bool is_tail<with_body> = true;
template<>
inline constexpr bool is_tail<with_sized_body> = true;
template<>
inline constexpr bool is_tail<with_length> = true;

template<class T>
inline constexpr bool is_part = is_tail<T>;
template<std::size_t N, class V>
inline constexpr bool is_part<hdr<N, V>> = true;

template<class... Parts>
consteval bool tail_is_last() noexcept
{
    const bool tails[] = {is_tail<Parts>..., false};
    for (std::size_t i = 0; i + 1 < sizeof...(Parts); ++i)
        if (tails[i])
            return false;
    return true;
}

// Начало строки заголовка «\nимя:» одной постоянной известной длины.
template<std::size_t N>
inline char* put_name(char* p, const fixed_name<N>& name) noexcept
{
    std::memcpy(p, name.line, N + 1);
    return p + N + 1;
}

// Место: перевод строки, имя, двоеточие, значение.
template<std::size_t N>
constexpr std::size_t part_bound(const hdr<N, text_value>& f) noexcept
{
    return N + 1 + 2 * f.value.text.size();
}

template<std::size_t N>
constexpr std::size_t part_bound(const hdr<N, wire_value>& f) noexcept
{
    return N + 1 + f.value.text.size();
}

template<std::size_t N>
constexpr std::size_t part_bound(const hdr<N, dec_value>&) noexcept
{
    return N + 1 + 20;
}

template<std::size_t N>
constexpr std::size_t part_bound(const hdr<N, hex_value>&) noexcept
{
    return N + 1 + 16;
}

// Строка content-length, пустая строка, тело, ноль.
constexpr std::size_t part_bound(const with_body& b) noexcept
{
    return content_length_bound + 2 + b.body.size() + 1;
}

constexpr std::size_t part_bound(const with_sized_body& b) noexcept
{
    return content_length_bound + 2 + b.body.size() + 1;
}

constexpr std::size_t part_bound(const with_length&) noexcept
{
    return content_length_bound + 2;
}

template<std::size_t N>
inline char* put_part(char* p, const hdr<N, text_value>& f) noexcept
{
    if (f.value.text.empty())
        return p;
    return put_escaped(put_name(p, f.name), f.value.text);
}

template<std::size_t N>
inline char* put_part(char* p, const hdr<N, wire_value>& f) noexcept
{
    if (f.value.text.empty())
        return p;
    return put(put_name(p, f.name), f.value.text);
}

template<std::size_t N>
inline char* put_part(char* p, const hdr<N, dec_value>& f) noexcept
{
    return put_dec(put_name(p, f.name), f.value.number);
}

template<std::size_t N>
inline char* put_part(char* p, const hdr<N, hex_value>& f) noexcept
{
    return put_hex(put_name(p, f.name), f.value.number);
}

inline char* put_part(char* p, const with_body& b) noexcept
{
    if (!b.body.empty())
        p = put_content_line(p, b.body.size());
    *p++ = '\n';
    *p++ = '\n';
    p = put(p, b.body);
    *p++ = '\0';
    return p;
}

inline char* put_part(char* p, const with_sized_body& b) noexcept
{
    p = put_content_line(p, b.body.size());
    *p++ = '\n';
    *p++ = '\n';
    p = put(p, b.body);
    *p++ = '\0';
    return p;
}

inline char* put_part(char* p, const with_length& b) noexcept
{
    p = put_content_line(p, b.size);
    *p++ = '\n';
    *p++ = '\n';
    return p;
}
// То же с учётом команды: в кадр без экранирования текст идёт как есть.
template<class Part>
inline char* put_part(char* p, const Part& part, bool raw) noexcept
{
    if constexpr (requires { part.value.text; part.name; })
    {
        if (raw) [[unlikely]]
        {
            if (part.value.text.empty())
                return p;
            return put(put_name(p, part.name), part.value.text);
        }
    }
    return put_part(p, part);
}

} // namespace detail

template<class Out, class... Parts>
    requires (detail::is_part<Parts> && ...)
void write_frame(Out& out, std::string_view cmd, const Parts&... parts)
{
    static_assert(detail::tail_is_last<Parts...>(), "тело кадра идёт последним аргументом");
    auto* start = out.reserve(cmd.size() + 3 + (std::size_t{0} + ... + detail::part_bound(parts)));
    auto* p = put(start, cmd);
    [[maybe_unused]] const bool raw = detail::raw_command(cmd);
    ((p = detail::put_part(p, parts, raw)), ...);
    if constexpr (!(detail::is_tail<Parts> || ...))
        p = put(p, detail::head_end);
    out.commit(static_cast<std::size_t>(p - start));
}

// Перекладка принятого кадра: новая команда и служебные заголовки, остальные заголовки читателя как есть, в проводном виде.
// skip(ключ) отсекает заголовки, которые перекладывать нельзя. Кадр без тела трубой: body в памяти.
template<class Out, class Reader, class Skip>
void write_forward(Out& out, std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip&& skip,
    std::string_view body)
{
    auto* start = out.reserve(detail::head_bound(cmd, extra) + reader.header_bound() + body.size() + 1);
    auto* p = detail::forward_head(start, cmd, extra, reader, skip, body.size());
    if (!body.empty())
        p = put(p, body);
    *p++ = '\0';
    out.commit(static_cast<std::size_t>(p - start));
}

// Только шапка: дальше body_size байт и завершающий ноль идут отдельно, например трубой.
template<class Out, class Reader, class Skip>
void write_forward_head(Out& out, std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip&& skip,
    std::uint64_t body_size)
{
    auto* start = out.reserve(detail::head_bound(cmd, extra) + reader.header_bound());
    auto* p = detail::forward_head(start, cmd, extra, reader, skip, body_size);
    out.commit(static_cast<std::size_t>(p - start));
}

// Шапка в свою память: нужно, когда шапку и тело кладёт вместе add_frame буфера. Возвращает длину.
template<class Reader, class Skip>
std::size_t forward_head_size_bound(std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip&&) noexcept
{
    return detail::head_bound(cmd, extra) + reader.header_bound();
}

template<class Reader, class Skip>
std::size_t write_forward_head_to(char* to, std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip&& skip,
    std::uint64_t body_size)
{
    return static_cast<std::size_t>(detail::forward_head(to, cmd, extra, reader, skip, body_size) - to);
}

// ---- кадры клиента ----

template<class Out>
void write_connect(Out& out, std::string_view host, std::string_view login, std::string_view passcode,
    std::string_view heart_beat = "0,0")
{
    // По STOMP 1.2 значения CONNECT не экранируются.
    write_frame(out, "CONNECT", header::accept_version(as_wire("1.2")), header::host(as_wire(host)), header::login(as_wire(login)),
        header::passcode(as_wire(passcode)), header::heart_beat(as_wire(heart_beat)));
}

// ack: auto, client или client-individual.
template<class Out>
void write_subscribe(Out& out, std::string_view destination, std::string_view id, std::string_view ack = {},
    std::string_view receipt = {}, std::string_view prefetch = {}, std::string_view stream_offset = {})
{
    write_frame(out, "SUBSCRIBE", header::destination(destination), header::id(id), header::ack(ack), header::receipt(receipt),
        header::prefetch_count(prefetch), header::stream_offset(stream_offset));
}

template<class Out>
void write_unsubscribe(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "UNSUBSCRIBE", header::id(id), header::receipt(receipt));
}

// SEND с заголовками приложения, которые уже в проводном виде: они не экранируются, пустые значения сохраняются.
// От вызывающего: ключ не пуст, в ключе и значении нет сырых перевода строки, возврата каретки и двоеточия, а
// экранирование в них корректное. Адрес и receipt экранируются; receipt пишется, если не пуст. content-length пишет
// только эта функция, всегда, в том числе 0: такой заголовок из wire_headers пропускается, иначе разбор взял бы его.
template<class Out>
void write_send_wire(Out& out, std::string_view destination, std::initializer_list<field> wire_headers, std::string_view body,
    std::string_view receipt = {})
{
    std::size_t bound = 5 + 12 + 2 * destination.size() + 1 + 8 + 2 * receipt.size() + 1
        + detail::content_length_bound + 1 + body.size() + 1;
    for (const auto& h : wire_headers)
        bound += h.key.size() + h.val.size() + 2;
    auto* start = out.reserve(bound);
    auto* p = put(start, detail::send_head.view());
    p = put_escaped(p, destination);
    if (!receipt.empty())
        p = put_escaped(put(p, header::receipt.line()), receipt);
    for (const auto& h : wire_headers)
    {
        if (name_is(h.key, header::content_length))
            continue;
        *p++ = '\n';
        p = put(p, h.key);
        *p++ = ':';
        p = put(p, h.val);
    }
    p = detail::put_content_line(p, body.size());
    *p++ = '\n';
    *p++ = '\n';
    p = put(p, body);
    *p++ = '\0';
    out.commit(static_cast<std::size_t>(p - start));
}

template<class Out>
void write_send(Out& out, std::string_view destination, std::string_view body, std::string_view receipt = {})
{
    write_frame(out, "SEND", header::destination(destination), header::receipt(receipt), with_body(body));
}

// id: значение заголовка ack из MESSAGE.
template<class Out>
void write_ack(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "ACK", header::id(id), header::receipt(receipt));
}

template<class Out>
void write_nack(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "NACK", header::id(id), header::receipt(receipt));
}

template<class Out>
void write_disconnect(Out& out, std::string_view receipt = {})
{
    write_frame(out, "DISCONNECT", header::receipt(receipt));
}

// ---- те же кадры с дополнительными полями ----
//
// Обязательные заголовки команда ставит сама, остальные перечисляются именами, последним может идти тело:
//   write_send(out, адрес, header::reply_to(очередь), header::receipt(номер), with_body(тело));

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_send(Out& out, std::string_view destination, const Parts&... parts)
{
    write_frame(out, "SEND", header::destination(destination), parts...);
}

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_subscribe(Out& out, std::string_view destination, std::string_view id, const Parts&... parts)
{
    write_frame(out, "SUBSCRIBE", header::destination(destination), header::id(id), parts...);
}

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_unsubscribe(Out& out, std::string_view id, const Parts&... parts)
{
    write_frame(out, "UNSUBSCRIBE", header::id(id), parts...);
}

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_ack(Out& out, std::string_view id, const Parts&... parts)
{
    write_frame(out, "ACK", header::id(id), parts...);
}

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_nack(Out& out, std::string_view id, const Parts&... parts)
{
    write_frame(out, "NACK", header::id(id), parts...);
}

template<class Out, class... Parts>
    requires (sizeof...(Parts) > 0 && (detail::is_part<Parts> && ...))
void write_disconnect(Out& out, const Parts&... parts)
{
    write_frame(out, "DISCONNECT", parts...);
}

// Транзакции: BEGIN, COMMIT, ABORT.
template<class Out, class... Parts>
    requires (detail::is_part<Parts> && ...)
void write_begin(Out& out, std::string_view transaction, const Parts&... parts)
{
    write_frame(out, "BEGIN", header::transaction(transaction), parts...);
}

template<class Out, class... Parts>
    requires (detail::is_part<Parts> && ...)
void write_commit(Out& out, std::string_view transaction, const Parts&... parts)
{
    write_frame(out, "COMMIT", header::transaction(transaction), parts...);
}

template<class Out, class... Parts>
    requires (detail::is_part<Parts> && ...)
void write_abort(Out& out, std::string_view transaction, const Parts&... parts)
{
    write_frame(out, "ABORT", header::transaction(transaction), parts...);
}

// ---- кадры сервера ----

template<class Out>
void write_connected(Out& out, std::uint64_t session)
{
    auto* start = out.reserve(detail::connected_head.size + 16 + detail::head_end.size());
    auto* p = put(start, detail::connected_head.view());
    p = put_hex(p, session);
    p = put(p, detail::head_end);
    out.commit(static_cast<std::size_t>(p - start));
}

// id в проводном виде: как пришёл в заголовке receipt.
template<class Out>
void write_receipt(Out& out, std::string_view id)
{
    auto* start = out.reserve(detail::receipt_head.size + id.size() + detail::head_end.size());
    auto* p = put(start, detail::receipt_head.view());
    p = put(p, id);
    p = put(p, detail::head_end);
    out.commit(static_cast<std::size_t>(p - start));
}

// receipt в проводном виде. Клиенту явно сказано, что тела нет: он мог ждать продолжения.
template<class Out>
void write_error(Out& out, std::string_view text, std::string_view receipt = {})
{
    auto* start = out.reserve(detail::error_head.size + text.size() + header::receipt_id.line().size() + receipt.size()
        + detail::empty_body_end.size);
    auto* p = put(start, detail::error_head.view());
    p = put(p, text);
    if (!receipt.empty())
        p = put(put(p, header::receipt_id.line()), receipt);
    p = put(p, detail::empty_body_end.view());
    out.commit(static_cast<std::size_t>(p - start));
}

} // namespace stomplay
