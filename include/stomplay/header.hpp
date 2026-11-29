// Заголовок кадра: то, что отдаёт читатель, и то, чем заголовок задаётся при записи.
//
// Имена известных заголовков — константы header::destination, header::reply_to и другие. Одно и то же имя служит
// и для записи, и для чтения, поэтому опечатка в имени не собирается:
//   write_frame(out, "SEND", header::destination(адрес), header::receipt(номер), with_body(тело));
//   if (h.is(header::subscription)) ...        reader.find(header::receipt_id).val
// Заголовок вне списка задаётся явно: hdr("x-app", значение). Его имя тоже проверяется при компиляции.
//
// У каждого имени две формы: text() — само имя, для сравнения с принятым ключом; line() — начало строки заголовка
// при записи, «\nимя:». Кадр пишется так: команда, затем каждая строка заголовка с переводом строки в начале, затем
// «\n\n» и тело. Обе формы собираются при компиляции из одного объявления named<"имя">.
//
// Значение при записи:
//   header::destination(text)             текст приложения: проверяется и экранируется; пустое значение — поля нет;
//   header::reply_to(as_wire(text))       текст уже в проводном виде: пишется как есть; пустое значение — поля нет;
//   header::timestamp(number)             целое: десятичная запись сразу на место, без временной строки;
//   header::session(as_hex(number))       то же шестнадцатеричной записью.
#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace stomplay {
namespace detail {

// Объявлена без определения: вызов при вычислении во время компиляции останавливает сборку.
void bad_header_name();

// Имя не пустое и без байтов, которые пришлось бы экранировать.
template<std::size_t N>
consteval void check_header_name(const char (&name)[N])
{
    if (N < 2)
        bad_header_name();
    for (std::size_t i = 0; i + 1 != N; ++i)
    {
        const char c = name[i];
        if (c == ':' || c == '\n' || c == '\r' || c == '\\' || c == '\0')
            bad_header_name();
    }
}

struct text_value
{
    std::string_view text;

    template<class T>
        requires std::convertible_to<const T&, std::string_view>
    constexpr text_value(const T& value) noexcept
        : text(value)
    {}
};

struct wire_value
{
    std::string_view text;
};

// Отрицательных значений у заголовков STOMP нет: число пишется как беззнаковое.
struct dec_value
{
    std::uint64_t number;

    template<std::integral T>
    constexpr dec_value(T value) noexcept
        : number(static_cast<std::uint64_t>(value))
    {}
};

struct hex_value
{
    std::uint64_t number;
};

template<class V>
struct value_kind
{
    using type = text_value;
};

template<>
struct value_kind<wire_value>
{
    using type = wire_value;
};

template<>
struct value_kind<hex_value>
{
    using type = hex_value;
};

template<class V>
    requires (std::integral<V> && !std::same_as<V, bool> && !std::same_as<V, char>)
struct value_kind<V>
{
    using type = dec_value;
};

// Имя поля, проверенное при компиляции. Хранится сразу началом строки заголовка: перевод строки, имя, двоеточие.
// Само имя — середина этой строки. Служит и параметром шаблона (у каждой константы header::... свой тип), и полем hdr.
template<std::size_t N>
struct fixed_name
{
    static constexpr std::size_t size = N - 1;
    char line[N + 2]{};

    consteval fixed_name(const char (&name)[N])
    {
        check_header_name(name);
        line[0] = '\n';
        for (std::size_t i = 0; i != size; ++i)
            line[i + 1] = name[i];
        line[N] = ':';
    }

    constexpr std::string_view text() const noexcept
    {
        return {line + 1, size};
    }
};

} // namespace detail

constexpr detail::wire_value as_wire(std::string_view text) noexcept
{
    return {text};
}

constexpr detail::hex_value as_hex(std::uint64_t number) noexcept
{
    return {number};
}

// Поле кадра для write_frame: имя и значение.
template<std::size_t N, class V>
struct hdr
{
    detail::fixed_name<N> name;
    V value;

    constexpr hdr(detail::fixed_name<N> field_name, V field_value) noexcept
        : name(field_name)
        , value(field_value)
    {}
};

template<std::size_t N, class V>
hdr(const char (&)[N], const V&) -> hdr<N, typename detail::value_kind<V>::type>;

template<std::size_t N, class V>
hdr(detail::fixed_name<N>, const V&) -> hdr<N, typename detail::value_kind<V>::type>;

// Имя известного заголовка. Вызов даёт поле для записи; у имён только для чтения (content-length пишет сам
// write_frame) вызова нет.
template<detail::fixed_name Name, bool Writable = true>
struct named
{
    static constexpr std::size_t size = Name.size;

    // Имя: для сравнения с принятым ключом.
    constexpr std::string_view text() const noexcept
    {
        return Name.text();
    }

    // Начало строки заголовка при записи: «\nимя:».
    constexpr std::string_view line() const noexcept
    {
        return {Name.line, size + 2};
    }

    template<class V>
        requires Writable
    constexpr auto operator()(const V& value) const noexcept
    {
        return hdr(Name, value);
    }
};

// Заголовок принятого кадра.
// Имя заголовка против литерала. Длина литерала известна при сборке, поэтому сравнение встраивается: вызова
// memcmp нет. Обычное key == "имя" идёт через string_view::compare и библиотечный memcmp, а на пути кадра это заметно.
template<std::size_t N>
constexpr bool name_is(std::string_view key, const char (&name)[N]) noexcept
{
    return key.size() == N - 1 && std::char_traits<char>::compare(key.data(), name, N - 1) == 0;
}

// То же против константы header::...
template<detail::fixed_name Name, bool Writable>
constexpr bool name_is(std::string_view key, named<Name, Writable>) noexcept
{
    return key.size() == Name.size && std::char_traits<char>::compare(key.data(), Name.line + 1, Name.size) == 0;
}

struct header
{
    std::string_view key;
    std::string_view val;
    // Парсер раскодировал экранирование: при записи его надо вернуть.
    bool decoded;
    // Заголовок лежит строкой «key:val» во входном буфере текущего feed, как пришёл: его можно копировать
    // вместе с соседними одним блоком. Ложь для разорванного между чтениями (он в арене) и раскодированного.
    bool wire{};

    // Сравнение имени с константой или литералом: длина известна при сборке, поэтому вызова memcmp нет.
    template<detail::fixed_name Name, bool Writable>
    constexpr bool is(named<Name, Writable> name) const noexcept
    {
        return name_is(key, name);
    }

    template<std::size_t N>
    constexpr bool is(const char (&name)[N]) const noexcept
    {
        return name_is(key, name);
    }

    // STOMP 1.2
    static constexpr named<"accept-version"> accept_version{};
    static constexpr named<"ack"> ack{};
    static constexpr named<"content-length", false> content_length{};
    static constexpr named<"content-type"> content_type{};
    static constexpr named<"destination"> destination{};
    static constexpr named<"heart-beat"> heart_beat{};
    static constexpr named<"host"> host{};
    static constexpr named<"id"> id{};
    static constexpr named<"login"> login{};
    static constexpr named<"message"> message{};
    static constexpr named<"message-id"> message_id{};
    static constexpr named<"passcode"> passcode{};
    static constexpr named<"receipt"> receipt{};
    static constexpr named<"receipt-id"> receipt_id{};
    static constexpr named<"server"> server{};
    static constexpr named<"session"> session{};
    static constexpr named<"subscription"> subscription{};
    static constexpr named<"transaction"> transaction{};
    static constexpr named<"version"> version{};
    // Свойства сообщения (AMQP через STOMP)
    static constexpr named<"amqp-message-id"> amqp_message_id{};
    static constexpr named<"amqp_type"> amqp_type{};
    static constexpr named<"app-id"> app_id{};
    static constexpr named<"cluster-id"> cluster_id{};
    static constexpr named<"content-encoding"> content_encoding{};
    static constexpr named<"correlation-id"> correlation_id{};
    static constexpr named<"delivery-mode"> delivery_mode{};
    static constexpr named<"expiration"> expiration{};
    static constexpr named<"persistent"> persistent{};
    static constexpr named<"priority"> priority{};
    static constexpr named<"redelivered"> redelivered{};
    static constexpr named<"reply-to"> reply_to{};
    static constexpr named<"timestamp"> timestamp{};
    static constexpr named<"user-id"> user_id{};
    // Подписка и очередь
    static constexpr named<"auto_delete"> auto_delete{};
    static constexpr named<"durable"> durable{};
    static constexpr named<"expires"> expires{};
    static constexpr named<"prefetch-count"> prefetch_count{};
    static constexpr named<"requeue"> requeue{};
    static constexpr named<"x-dead-letter-exchange"> dead_letter_exchange{};
    static constexpr named<"x-dead-letter-routing-key"> dead_letter_routing_key{};
    static constexpr named<"x-max-length"> max_length{};
    static constexpr named<"x-max-length-bytes"> max_length_bytes{};
    static constexpr named<"x-max-priority"> max_priority{};
    static constexpr named<"x-message-ttl"> message_ttl{};
    static constexpr named<"x-original-exchange"> original_exchange{};
    static constexpr named<"x-original-routing-key"> original_routing_key{};
    static constexpr named<"x-queue-name"> queue_name{};
    static constexpr named<"x-queue-type"> queue_type{};
    static constexpr named<"x-stream-offset"> stream_offset{};
    // Сумма тела: считает и сверяет клиент, сервер её хранит вместе с кадром. x-checksum — до 64 бит шестнадцатеричными
    // цифрами (длиннее — ERROR на SEND); x-checksum-type — алгоритм, по умолчанию crc32c. При восстановлении после
    // отключения питания сервер по флагу запуска может сверить crc32c и xxh64; другие алгоритмы он не проверяет.
    static constexpr named<"x-checksum"> checksum{};
    static constexpr named<"x-checksum-type"> checksum_type{};
    static constexpr std::size_t checksum_max_digits = 16;
};

} // namespace stomplay
