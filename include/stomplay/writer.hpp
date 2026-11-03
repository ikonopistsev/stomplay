// Генераторы кадров в наши буферы. Буфер это любой тип с char* reserve(size) и commit(size), например infinitypipe::batch_out:
// кадр собирается сразу на месте, без промежуточной памяти. Значения заголовков экранируются, кроме CONNECT и CONNECTED:
// там по STOMP 1.2 экранирования нет. Большое тело пишет не генератор: write_head отдаёт шапку, остальное идёт трубой.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>

namespace stomplay {

inline char* put(char* to, std::string_view text) noexcept
{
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

inline char* put_dec(char* to, std::uint64_t value) noexcept
{
    char tmp[20];
    int n = 0;
    do
        tmp[n++] = static_cast<char>('0' + value % 10);
    while (value /= 10);
    while (n)
        *to++ = tmp[--n];
    return to;
}

inline char* put_escaped(char* to, std::string_view text) noexcept
{
    for (char c : text)
    {
        switch (c)
        {
        case '\\': *to++ = '\\'; *to++ = '\\'; break;
        case '\n': *to++ = '\\'; *to++ = 'n'; break;
        case '\r': *to++ = '\\'; *to++ = 'r'; break;
        case ':': *to++ = '\\'; *to++ = 'c'; break;
        default: *to++ = c;
        }
    }
    return to;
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

inline constexpr std::string_view content_length_key = "content-length:";
// Длинное десятичное значение content-length и переводы строк.
inline constexpr std::size_t content_length_bound = content_length_key.size() + 20 + 1;

inline std::size_t head_bound(std::string_view cmd, std::initializer_list<field> headers) noexcept
{
    std::size_t rc = cmd.size() + 1 + content_length_bound + 1;
    for (const auto& h : headers)
        rc += 2 * (h.key.size() + h.val.size()) + 2;
    return rc;
}

inline char* put_head(char* p, std::string_view cmd, std::initializer_list<field> headers, escaping mode) noexcept
{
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

template<class Reader, class Skip>
char* forward_head(char* p, std::string_view cmd, std::initializer_list<field> extra, const Reader& reader, Skip& skip,
    std::uint64_t body_size)
{
    p = put_head(p, cmd, extra, escaping::on);
    reader.each_header([&](const auto& h) {
        if (h.key == "content-length" || skip(h.key))
            return;
        p = h.decoded ? put_escaped(p, h.key) : put(p, h.key);
        *p++ = ':';
        p = h.decoded ? put_escaped(p, h.val) : put(p, h.val);
        *p++ = '\n';
    });
    p = put_content_length(p, body_size);
    *p++ = '\n';
    return p;
}

} // namespace detail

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
    write_frame(out, "CONNECT", {{"accept-version", "1.2"}, {"host", host}, {"login", login}, {"passcode", passcode},
        {"heart-beat", heart_beat}}, {}, escaping::off);
}

// ack: auto, client или client-individual.
template<class Out>
void write_subscribe(Out& out, std::string_view destination, std::string_view id, std::string_view ack = {},
    std::string_view receipt = {}, std::string_view prefetch = {}, std::string_view stream_offset = {})
{
    write_frame(out, "SUBSCRIBE", {{"destination", destination}, {"id", id}, {"ack", ack}, {"receipt", receipt},
        {"prefetch-count", prefetch}, {"x-stream-offset", stream_offset}});
}

template<class Out>
void write_unsubscribe(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "UNSUBSCRIBE", {{"id", id}, {"receipt", receipt}});
}

template<class Out>
void write_send(Out& out, std::string_view destination, std::string_view body, std::string_view receipt = {})
{
    write_frame(out, "SEND", {{"destination", destination}, {"receipt", receipt}}, body);
}

// id: значение заголовка ack из MESSAGE.
template<class Out>
void write_ack(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "ACK", {{"id", id}, {"receipt", receipt}});
}

template<class Out>
void write_nack(Out& out, std::string_view id, std::string_view receipt = {})
{
    write_frame(out, "NACK", {{"id", id}, {"receipt", receipt}});
}

template<class Out>
void write_disconnect(Out& out, std::string_view receipt = {})
{
    write_frame(out, "DISCONNECT", {{"receipt", receipt}});
}

// ---- кадры сервера ----

template<class Out>
void write_connected(Out& out, std::uint64_t session)
{
    auto* start = out.reserve(128);
    auto* p = put(start, "CONNECTED\nversion:1.2\nserver:stompd\nheart-beat:0,0\nsession:0x");
    p = put_hex(p, session);
    p = put(p, std::string_view("\n\n\0", 3));
    out.commit(static_cast<std::size_t>(p - start));
}

// id в проводном виде: как пришёл в заголовке receipt.
template<class Out>
void write_receipt(Out& out, std::string_view id)
{
    auto* start = out.reserve(id.size() + 24);
    auto* p = put(start, "RECEIPT\nreceipt-id:");
    p = put(p, id);
    p = put(p, std::string_view("\n\n\0", 3));
    out.commit(static_cast<std::size_t>(p - start));
}

// receipt в проводном виде. Клиенту явно сказано, что тела нет: он мог ждать продолжения.
template<class Out>
void write_error(Out& out, std::string_view text, std::string_view receipt = {})
{
    auto* start = out.reserve(text.size() + receipt.size() + 64);
    auto* p = put(start, "ERROR\nmessage:");
    p = put(p, text);
    if (!receipt.empty())
    {
        p = put(p, "\nreceipt-id:");
        p = put(p, receipt);
    }
    p = put(p, std::string_view("\ncontent-length:0\n\n\0", 20));
    out.commit(static_cast<std::size_t>(p - start));
}

} // namespace stomplay
