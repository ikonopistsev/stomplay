// Сессия сервера: состояние протокола одного соединения и допуск команд. Кадр приходит из reader.feed; сессия
// проверяет, что команда сейчас допустима и обязательные поля на месте, и отдаёт её хуку приложения. Очереди, подписки,
// запись ответов и закрытие соединения остаются у приложения.
//
// Хуки — методы обработчика, который приложение передаёт в вызов. Вызовы статические: обработчик — параметр шаблона,
// виртуальных функций и std::function нет. Все вызовы идут в потоке соединения.
//
//   std::optional<refusal> on_connect(const Reader&);
//       CONNECT или STOMP от клиента, который ещё не вошёл. Приложение пишет CONNECTED. Возврат причины отклоняет вход.
//   void on_send(const send_message<Reader>&);
//       SEND с непустым адресом: хук интеграции. По адресу приложение выбирает очередь или exchange и пишет запись
//       прямо в память получателя (record_bound, put_record). Отказать может только приложение, своей причиной.
//   std::optional<refusal> on_subscribe(const Reader&, const subscribe_request&);
//       Адрес и id непусты. Занят ли id, знает приложение: refusal::subscribe_id_in_use.
//   std::optional<refusal> on_unsubscribe(const Reader&, const unsubscribe_request&);
//       Есть ли такая подписка, знает приложение: refusal::subscription_not_found.
//   void on_disconnect(const Reader&, const service_value& receipt);
//       Допуск уже закрыт. Приложение пишет квитанцию и закрывает соединение.
//   void on_refuse(refusal, std::string_view receipt_wire);
//       Отказ по протоколу. Допуск уже закрыт, на один отказ вызов ровно один. Приложение пишет ERROR
//       (write_refusal) и закрывает соединение.
//   std::optional<refusal> on_other(const Reader&);
//       Необязательный: всё, чего нет в server_command, после входа. Команду даёт frame.method(). Сюда приходят не
//       только ACK, NACK, BEGIN, COMMIT и ABORT, но и кадры сервера (MESSAGE, RECEIPT, ERROR, CONNECTED) и неизвестная
//       команда: всё, что приложение не поддерживает, хук обязан отклонить сам. Без хука — refusal::not_implemented.
//
// Результат хука: std::nullopt — команда принята либо приложение уже оформило отказ само (свой ERROR и stop()).
// Причина — поручение сессии: она закрывает допуск и зовёт on_refuse ровно один раз, даже если хук успел вызвать stop().
// Кадр и всё, что на него ссылается (send_message, service_value), действительны до выхода из хука. Из хука нельзя
// снова входить в on_frame этой сессии. Пока идёт on_connect, connected() ещё ложно.
// SEND в транзакции приходит в on_send, как обычный: заголовок transaction в запись не попадает, приложению он
// доступен через message.frame().
//
// Какой отказ получает какая команда и с каким receipt:
//   любая команда, кроме CONNECT, до входа     not_implemented         без receipt
//   повторный CONNECT                          already_connected       без receipt
//   SEND без адреса                            destination_empty       без receipt
//   SUBSCRIBE без адреса, без id               destination_empty, subscribe_id_empty    первый receipt
//   отказ хука SUBSCRIBE, UNSUBSCRIBE          причина хука            первый receipt
//   отказ хука CONNECT, on_other               причина хука            без receipt
//   команда без хука on_other                  not_implemented         без receipt
//
// Свою причину отказа (нет места, нет прав, нет труб) приложение оформляет само: пишет ERROR, вызывает stop() и
// возвращает std::nullopt.
// Хуки не бросают исключений: их зовут из noexcept-обработчиков читателя.
#pragma once

#include "stomplay/server.hpp"

#include <optional>
#include <string_view>
#include <utility>

namespace stomplay {

class server_session
{
    bool connected_{};
    bool stopped_{};

    // Допуск закрывается до вызова хука: что бы хук ни сделал, второго отказа и новых команд не будет.
    template<class Handler>
    void refuse(Handler& handler, refusal reason, std::string_view receipt_wire = {})
    {
        stopped_ = true;
        handler.on_refuse(reason, receipt_wire);
    }

    template<class Reader, class Handler>
    void on_cold(const Reader& frame, Handler& handler, server_command cmd)
    {
        if (cmd == server_command::connect)
        {
            if (connected_)
            {
                refuse(handler, refusal::already_connected);
                return;
            }
            const std::optional<refusal> reason = handler.on_connect(frame);
            if (reason)
            {
                refuse(handler, *reason);
                return;
            }
            // Хук мог закрыть соединение своей причиной (stop): тогда клиент не вошёл.
            connected_ = !stopped_;
            return;
        }
        if (!connected_)
        {
            refuse(handler, refusal::not_implemented);
            return;
        }
        switch (cmd)
        {
        case server_command::subscribe:
        {
            subscribe_request request;
            std::optional<refusal> reason = parse_subscribe(frame, request);
            if (!reason)
                reason = handler.on_subscribe(frame, std::as_const(request));
            if (reason)
                refuse(handler, *reason, request.receipt);
            break;
        }
        case server_command::unsubscribe:
        {
            unsubscribe_request request;
            parse_unsubscribe(frame, request);
            const std::optional<refusal> reason = handler.on_unsubscribe(frame, std::as_const(request));
            if (reason)
                refuse(handler, *reason, request.receipt);
            break;
        }
        case server_command::disconnect:
            // Приём команд кончается раньше, чем закроется соединение.
            stopped_ = true;
            handler.on_disconnect(frame, find_receipt(frame));
            break;
        default:
            if constexpr (requires { handler.on_other(frame); })
            {
                const std::optional<refusal> reason = handler.on_other(frame);
                if (reason)
                    refuse(handler, *reason);
            }
            else
                refuse(handler, refusal::not_implemented);
        }
    }

public:
    // Клиент вошёл: CONNECT принят.
    bool connected() const noexcept
    {
        return connected_;
    }

    // Допуск закрыт: был отказ, DISCONNECT или stop().
    bool stopped() const noexcept
    {
        return stopped_;
    }

    // Приложение закрывает соединение: своя ошибка, обрыв, отказ хранилища. Кадры и шапки дальше в хуки не идут.
    // Разбор текущего входа при этом не прерывается: читатель дочитает его, сессия остальное пропустит.
    void stop() noexcept
    {
        stopped_ = true;
    }

    // Кадр из reader.feed.
    template<class Reader, class Handler>
    void on_frame(const Reader& frame, Handler&& handler)
    {
        if (stopped_) [[unlikely]]
            return;
        const server_command cmd = frame.cmd();
        if (cmd == server_command::send) [[likely]]
        {
            if (!connected_) [[unlikely]]
            {
                refuse(handler, refusal::not_implemented);
                return;
            }
            const send_message<Reader> message(frame);
            if (message.destination().empty()) [[unlikely]]
            {
                refuse(handler, refusal::destination_empty);
                return;
            }
            handler.on_send(message);
            return;
        }
        on_cold(frame, handler, cmd);
    }

    // Шапка из reader.feed (обработчик on_head): пока допуск открыт, приложение решает судьбу тела до его прихода.
    // Шапка приходит раньше, чем on_frame проверит команду: обработчик увидит и шапку кадра, который сессия потом
    // отклонит, в том числе до входа. После stop() и после отказа шапки не доставляются.
    template<class Reader, class OnHead>
    void on_head(const Reader& reader, OnHead&& on_head)
    {
        if (!stopped_) [[likely]]
            on_head(reader);
    }
};

} // namespace stomplay
