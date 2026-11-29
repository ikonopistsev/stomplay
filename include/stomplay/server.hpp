// Типовые операции сервера над кадрами клиента: причины отказа, разбор служебных заголовков команд, запись сообщения
// для очереди, кадр MESSAGE подписчику. Состояния здесь нет: это функции над кадром читателя. Очереди, подписки,
// маршрут и момент ответа остаются у приложения.
//
// Поведение совпадает с брокером stomperd до переноса: SEND берёт первый непустой destination; SUBSCRIBE и
// UNSUBSCRIBE берут первые значения, в том числе пустые; receipt — первый; id в SEND идёт подписчику как заголовок
// приложения.
#pragma once

#include "stomplay/reader.hpp"
#include "stomplay/writer.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace stomplay {

// Причины отказа по протоколу. text() даёт текст заголовка message кадра ERROR.
enum class refusal : std::uint8_t
{
    not_implemented,
    already_connected,
    destination_empty,
    subscribe_id_empty,
    subscribe_id_in_use,
    subscription_not_found,
    body_too_large,
    ack_mode_unknown,
    ack_id_empty
};

constexpr std::string_view text(refusal reason) noexcept
{
    switch (reason)
    {
    case refusal::not_implemented: return "method not implemented";
    case refusal::already_connected: return "already connected";
    case refusal::destination_empty: return "destination empty";
    case refusal::subscribe_id_empty: return "subscribe id empty";
    case refusal::subscribe_id_in_use: return "subscribe id in use";
    case refusal::subscription_not_found: return "subscription not found";
    case refusal::body_too_large: return "body too large";
    case refusal::ack_mode_unknown: return "unknown ack mode";
    case refusal::ack_id_empty: return "ack id empty";
    }
    return "method not implemented";
}

// Значение служебного заголовка: ссылка на кадр, действительна до выхода из обработчика кадра.
struct service_value
{
    std::string_view text{};
    // Парсер раскодировал значение: в проводном виде экранирование надо вернуть.
    bool decoded{};
    // Заголовок был в кадре, пусть и с пустым значением.
    bool present{};

    bool empty() const noexcept
    {
        return text.empty();
    }

    // Проводной вид без копии, если значение не раскодировано; иначе оно собирается в scratch.
    std::string_view wire(std::string& scratch) const
    {
        if (!decoded) [[likely]]
            return text;
        scratch = wire_text(text, true);
        return scratch;
    }

    // Проводной вид своей строкой: для значений, которые переживают кадр.
    std::string wire() const
    {
        return wire_text(text, decoded);
    }
};

// Что SEND делает с заголовком: адрес и квитанцию забирает сервер, служебные заголовки доставки отбрасываются,
// остальное идёт подписчику как есть.
enum class send_field : std::uint8_t { app, destination, receipt, drop };

// Сначала длина, затем одно сравнение известной длины: для заголовка приложения это обычно только switch.
constexpr send_field classify_send(std::string_view key) noexcept
{
    switch (key.size())
    {
    case header::ack.size: return name_is(key, header::ack) ? send_field::drop : send_field::app;
    case header::receipt.size: return name_is(key, header::receipt) ? send_field::receipt : send_field::app;
    case header::message_id.size: return name_is(key, header::message_id) ? send_field::drop : send_field::app;
    case header::destination.size:
        static_assert(header::destination.size == header::transaction.size);
        return name_is(key, header::destination) ? send_field::destination
            : name_is(key, header::transaction) ? send_field::drop : send_field::app;
    case header::subscription.size: return name_is(key, header::subscription) ? send_field::drop : send_field::app;
    case header::content_length.size: return name_is(key, header::content_length) ? send_field::drop : send_field::app;
    default: return send_field::app;
    }
}

// Разобранный SEND, готовый к передаче в очередь или exchange. Конструктор делает один обход заголовков: находит адрес
// и квитанцию и считает место под запись; put_record делает второй обход и пишет запись в память получателя.
// Адрес может оказаться пустым: это проверяет вызывающий (отказ destination_empty).
// Ссылается на кадр: действителен до выхода из обработчика кадра.
template<class Reader>
class send_message
{
    const Reader& frame_;
    service_value destination_{};
    service_value receipt_{};
    std::size_t headers_bound_{};

public:
    explicit send_message(const Reader& frame) noexcept
        : frame_(frame)
    {
        frame.each_header([&](const header& h) {
            // Раскодированный заголовок при записи может вырасти вдвое.
            headers_bound_ += 2 * (h.key.size() + h.val.size()) + 2;
            switch (classify_send(h.key))
            {
            case send_field::destination:
                if (destination_.text.empty())
                    destination_ = {h.val, h.decoded, true};
                break;
            case send_field::receipt:
                if (!receipt_.present)
                    receipt_ = {h.val, h.decoded, true};
                break;
            default:
                break;
            }
        });
    }

    const Reader& frame() const noexcept
    {
        return frame_;
    }

    // Куда: по адресу приложение выбирает очередь или exchange. Пустой адрес — отказ destination_empty.
    // Значения возвращаются копией: ссылаются на кадр, а не на этот объект, и переживают временный prepare_send(f).
    service_value destination() const noexcept
    {
        return destination_;
    }

    service_value receipt() const noexcept
    {
        return receipt_;
    }

    // Тело в памяти. Если тело снято в трубу, оно пусто, а размер даёт external_body().
    std::string_view body() const noexcept
    {
        return frame_.body();
    }

    std::uint64_t external_body() const noexcept
    {
        return frame_.external_body();
    }

    std::uint64_t body_size() const noexcept
    {
        const auto external = frame_.external_body();
        return external ? external : frame_.body().size();
    }

    // Сколько места нужно под запись.
    std::size_t record_bound() const noexcept
    {
        return headers_bound_ + detail::content_length_bound + 1 + (frame_.external_body() ? 0 : frame_.body().size() + 1);
    }

    // Запись сообщения в память получателя: заголовки приложения в проводном виде, content-length, пустая строка.
    // Тело в памяти дописывается вместе с завершающим нулём. Тело в трубе не пишется: его и ноль после него
    // передаёт приложение, а запись кончается пустой строкой. Возвращает длину записи.
    std::size_t put_record(char* to) const noexcept
    {
        const auto skip = [](std::string_view key) noexcept { return classify_send(key) != send_field::app; };
        auto* p = put_app_headers(to, frame_, skip);
        p = detail::put_content_length(p, body_size());
        *p++ = '\n';
        if (!frame_.external_body())
        {
            p = put(p, frame_.body());
            *p++ = '\0';
        }
        return static_cast<std::size_t>(p - to);
    }
};

template<class Reader>
send_message<Reader> prepare_send(const Reader& frame) noexcept
{
    return send_message<Reader>(frame);
}

// Первый receipt кадра: у DISCONNECT и везде, где нужна только квитанция. Годится для любой команды: у CONNECT
// значения буквальные, читатель не помечает их раскодированными, и wire() возвращает их как есть.
template<class Reader>
service_value find_receipt(const Reader& frame) noexcept
{
    service_value receipt{};
    frame.each_header([&](const header& h) {
        if (!receipt.present && h.is(header::receipt))
            receipt = {h.val, h.decoded, true};
    });
    return receipt;
}

// Режим подтверждения подписки (заголовок ack): auto — сообщение выдано, как только отправлено; client — ACK
// подтверждает его и все прежние сообщения подписки; client-individual — только его.
enum class ack_mode : std::uint8_t
{
    automatic,
    client,
    individual
};

// SUBSCRIBE: значения в проводном виде своими строками, они переживают кадр (запись подписки, начало MESSAGE).
struct subscribe_request
{
    std::string destination{};
    std::string id{};
    std::string receipt{};
    ack_mode ack{ack_mode::automatic};
    // Заголовок был в кадре, пусть и с пустым значением.
    bool has_destination{};
    bool has_id{};
    bool has_receipt{};
};

// Берёт первые destination, id, receipt и ack. Отказ: пустой адрес, затем пустой id, затем режим ack не из трёх
// (auto, client, client-individual); нет заголовка ack — auto. Занят ли id, знает приложение.
// Запрос заполняется и при отказе: его receipt нужен для ERROR.
template<class Reader>
std::optional<refusal> parse_subscribe(const Reader& frame, subscribe_request& request)
{
    service_value destination{};
    service_value id{};
    service_value receipt{};
    service_value ack{};
    frame.each_header([&](const header& h) {
        if (!destination.present && h.is(header::destination))
            destination = {h.val, h.decoded, true};
        else if (!id.present && h.is(header::id))
            id = {h.val, h.decoded, true};
        else if (!receipt.present && h.is(header::receipt))
            receipt = {h.val, h.decoded, true};
        else if (!ack.present && h.is(header::ack))
            ack = {h.val, h.decoded, true};
    });
    request.destination = destination.wire();
    request.id = id.wire();
    request.receipt = receipt.wire();
    request.has_destination = destination.present;
    request.has_id = id.present;
    request.has_receipt = receipt.present;
    if (request.destination.empty())
        return refusal::destination_empty;
    if (request.id.empty())
        return refusal::subscribe_id_empty;
    if (!ack.present || ack.text == "auto")
        request.ack = ack_mode::automatic;
    else if (ack.text == "client")
        request.ack = ack_mode::client;
    else if (ack.text == "client-individual")
        request.ack = ack_mode::individual;
    else
        return refusal::ack_mode_unknown;
    return std::nullopt;
}

// ACK и NACK: первые id, receipt и transaction. Значения — ссылки на кадр, действительны до выхода из обработчика.
// Отказ: пустой id. Чьё это сообщение и есть ли оно, знает приложение.
struct ack_request
{
    service_value id{};
    service_value receipt{};
    service_value transaction{};
};

template<class Reader>
std::optional<refusal> parse_ack(const Reader& frame, ack_request& request)
{
    frame.each_header([&](const header& h) {
        if (!request.id.present && h.is(header::id))
            request.id = {h.val, h.decoded, true};
        else if (!request.receipt.present && h.is(header::receipt))
            request.receipt = {h.val, h.decoded, true};
        else if (!request.transaction.present && h.is(header::transaction))
            request.transaction = {h.val, h.decoded, true};
    });
    if (request.id.empty())
        return refusal::ack_id_empty;
    return std::nullopt;
}

// UNSUBSCRIBE: первые id и receipt. Есть ли такая подписка, знает приложение.
struct unsubscribe_request
{
    std::string id{};
    std::string receipt{};
    bool has_id{};
    bool has_receipt{};
};

template<class Reader>
void parse_unsubscribe(const Reader& frame, unsubscribe_request& request)
{
    service_value id{};
    service_value receipt{};
    frame.each_header([&](const header& h) {
        if (!id.present && h.is(header::id))
            id = {h.val, h.decoded, true};
        else if (!receipt.present && h.is(header::receipt))
            receipt = {h.val, h.decoded, true};
    });
    request.id = id.wire();
    request.receipt = receipt.wire();
    request.has_id = id.present;
    request.has_receipt = receipt.present;
}

// Начало кадра MESSAGE для подписки: оно не меняется от сообщения к сообщению. Значения в проводном виде.
inline std::string message_prefix(std::string_view id_wire, std::string_view destination_wire)
{
    std::string prefix;
    prefix.reserve(detail::message_head.size + id_wire.size() + header::destination.line().size() + destination_wire.size()
        + header::message_id.line().size());
    prefix += detail::message_head.view();
    prefix += id_wire;
    prefix += header::destination.line();
    prefix += destination_wire;
    prefix += header::message_id.line();
    return prefix;
}

// MESSAGE из начала кадра подписки, номера сообщения и записи очереди (см. send_message::put_record).
// Запись малого сообщения кончается телом и нулём: получается кадр целиком. Запись большого кончается пустой строкой:
// получается шапка, а тело и ноль уходят следом из трубы.
constexpr std::size_t message_bound(std::string_view prefix, std::size_t record_size) noexcept
{
    return prefix.size() + 16 + 1 + record_size;
}

inline char* put_message(char* to, std::string_view prefix, std::uint64_t message_id, std::string_view record) noexcept
{
    auto* p = put(to, prefix);
    p = put_hex(p, message_id);
    *p++ = '\n';
    return put(p, record);
}

template<class Out>
void write_message(Out& out, std::string_view prefix, std::uint64_t message_id, std::string_view record)
{
    auto* start = out.reserve(message_bound(prefix, record.size()));
    out.commit(static_cast<std::size_t>(put_message(start, prefix, message_id, record) - start));
}

// То же для подписки с ручным подтверждением: следом за message-id строка ack с номером выдачи (шестнадцатеричным).
// Его клиент вернёт в id кадра ACK или NACK.
constexpr std::size_t message_ack_bound(std::string_view prefix, std::size_t record_size) noexcept
{
    return message_bound(prefix, record_size) + header::ack.line().size() + 16;
}

inline char* put_message(char* to, std::string_view prefix, std::uint64_t message_id, std::uint64_t ack_id,
    std::string_view record) noexcept
{
    auto* p = put(to, prefix);
    p = put_hex(p, message_id);
    p = put(p, header::ack.line());
    p = put_hex(p, ack_id);
    *p++ = '\n';
    return put(p, record);
}

template<class Out>
void write_message(Out& out, std::string_view prefix, std::uint64_t message_id, std::uint64_t ack_id, std::string_view record)
{
    auto* start = out.reserve(message_ack_bound(prefix, record.size()));
    out.commit(static_cast<std::size_t>(put_message(start, prefix, message_id, ack_id, record) - start));
}

// Кадр ERROR с текстом причины; receipt в проводном виде, пустой не пишется.
template<class Out>
void write_refusal(Out& out, refusal reason, std::string_view receipt_wire = {})
{
    write_error(out, text(reason), receipt_wire);
}

} // namespace stomplay
