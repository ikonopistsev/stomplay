// Читатель кадров поверх stomptalk v200: разметка потока на кадры, команда, заголовки, тело.
// Пока кадр лежит во входном буфере, всё это ссылки на него. Разорванный между чтениями кадр и раскодированные
// элементы копируются в свой буфер. Читатель сервера и читатель клиента отличаются только набором команд.
#pragma once

#include <stomptalk/method.hpp>
#include <stomptalk/parser.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace stomplay {

struct header
{
    std::string_view key;
    std::string_view val;
    // Парсер раскодировал экранирование: при записи его надо вернуть.
    bool decoded;
};

// Что приходит серверу от клиента.
enum class server_command { connect, send, subscribe, unsubscribe, disconnect, other };

struct server_traits
{
    using command = server_command;

    static constexpr command from(stomptalk_method method) noexcept
    {
        switch (method)
        {
        case st_method_send: return command::send;
        case st_method_subscribe: return command::subscribe;
        case st_method_unsubscribe: return command::unsubscribe;
        case st_method_connect:
        case st_method_stomp: return command::connect;
        case st_method_disconnect: return command::disconnect;
        default: return command::other;
        }
    }
};

// Что приходит клиенту от сервера.
enum class client_command { connected, message, receipt, error, other };

struct client_traits
{
    using command = client_command;

    static constexpr command from(stomptalk_method method) noexcept
    {
        switch (method)
        {
        case st_method_connected: return command::connected;
        case st_method_message: return command::message;
        case st_method_receipt: return command::receipt;
        case st_method_error: return command::error;
        default: return command::other;
        }
    }
};

template<class Traits>
class basic_reader
{
public:
    using command = typename Traits::command;

private:
    struct item
    {
        const char* ptr;
        std::size_t size;
        bool in_arena;
    };

    struct field
    {
        item key, val;
        bool decoded;
    };

    using hook_type = stomptalk::parser_hook<basic_reader>;
    friend hook_type;

    static constexpr std::size_t max_headers = 65536;

    stomptalk::parser<basic_reader> parser_{};
    hook_type hook_{*this};
    std::vector<field> fields_{};
    std::string arena_{};
    item body_{};
    // Тело снято мимо разбора прямо в трубу: разбор видит только его длину.
    std::uint64_t external_body_{};
    bool body_started_{};
    command cmd_{command::other};
    const char* begin_{};
    const char* end_{};
    const char* last_end_{};
    void (*deliver_)(void*, const basic_reader&){};
    void* handler_{};
    void (*deliver_head_)(void*, const basic_reader&){};
    void* head_handler_{};

    bool in_input(const char* p) const noexcept
    {
        return p >= begin_ && p <= end_;
    }

    item keep(const char* at, std::size_t size)
    {
        if (in_input(at))
            return {at, size, false};
        const auto off = arena_.size();
        arena_.append(at, size);
        return {reinterpret_cast<const char*>(off), size, true};
    }

    item spill(item i)
    {
        if (i.in_arena)
            return i;
        const auto off = arena_.size();
        arena_.append(i.ptr, i.size);
        return {reinterpret_cast<const char*>(off), i.size, true};
    }

    std::string_view text(item i) const noexcept
    {
        if (i.in_arena)
            return {arena_.data() + reinterpret_cast<std::size_t>(i.ptr), i.size};
        return {i.ptr, i.size};
    }

    void on_frame(hook_type&, const char*) noexcept
    {
        fields_.clear();
        arena_.clear();
        body_ = {};
        external_body_ = 0;
        body_started_ = false;
        cmd_ = command::other;
    }

    void on_method(hook_type&, const char* at, std::size_t size) noexcept
    {
        cmd_ = Traits::from(stomptalk::method_from(at, size));
    }

    void on_hdr_key(hook_type& hook, const char* at, std::size_t size) noexcept
    {
        if (fields_.size() == max_headers)
        {
            hook.set(stomptalk_error_too_big);
            return;
        }
        fields_.push_back({keep(at, size), {}, !in_input(at)});
    }

    void on_hdr_val(hook_type&, const char* at, std::size_t size) noexcept
    {
        auto& f = fields_.back();
        f.val = keep(at, size);
        f.decoded = f.decoded || !in_input(at);
    }

    void on_head(hook_type&, const char*) noexcept
    {
        if (deliver_head_)
            deliver_head_(head_handler_, *this);
    }

    void on_body(hook_type&, const void* data, std::size_t size) noexcept
    {
        auto at = static_cast<const char*>(data);
        body_started_ = true;
        if (!body_.size && in_input(at))
        {
            body_ = {at, size, false};
            return;
        }
        body_ = spill(body_);
        arena_.append(at, size);
        body_.size += size;
    }

    void on_frame_end(hook_type&, const char* at) noexcept
    {
        last_end_ = at;
        deliver_(handler_, *this);
        fields_.clear();
        arena_.clear();
        body_ = {};
        external_body_ = 0;
        body_started_ = false;
    }

    // Кадр не закончился: входной буфер будет перезаписан следующим чтением.
    void spill_all()
    {
        for (auto& f : fields_)
        {
            f.key = spill(f.key);
            f.val = spill(f.val);
        }
        body_ = spill(body_);
    }

public:
    command cmd() const noexcept
    {
        return cmd_;
    }

    template<class F>
    void each_header(F&& fn) const
    {
        for (const auto& f : fields_)
            fn(header{text(f.key), text(f.val), f.decoded});
    }

    // Первый заголовок с таким именем: по STOMP только он и действует. found: был ли он вообще.
    header find(std::string_view key, bool* found = nullptr) const noexcept
    {
        for (const auto& f : fields_)
        {
            if (text(f.key) == key)
            {
                if (found)
                    *found = true;
                return {text(f.key), text(f.val), f.decoded};
            }
        }
        if (found)
            *found = false;
        return {};
    }

    // Раскодированный заголовок при записи может вырасти вдвое.
    std::size_t header_bound() const noexcept
    {
        std::size_t rc = 0;
        for (const auto& f : fields_)
            rc += 2 * (f.key.size + f.val.size) + 2;
        return rc;
    }

    std::string_view body() const noexcept
    {
        return text(body_);
    }

    // Разбор стоит внутри тела с известной длиной не меньше threshold: остальное можно снять мимо него.
    std::uint64_t big_body_left(std::uint64_t threshold) const noexcept
    {
        return body_started_ && hook_.has_content_length() && hook_.content_length() >= threshold
            ? hook_.content_left() : 0;
    }

    // Текущий кадр объявил тело больше limit: видно уже по заголовку, без единого байта тела.
    bool body_over(std::uint64_t limit) const noexcept
    {
        return hook_.has_content_length() && hook_.content_left() && hook_.content_length() > limit;
    }

    std::uint64_t content_length() const noexcept
    {
        return hook_.content_length();
    }

    // Начало тела, которое уже попало в разбор, забирает вызывающий.
    void drop_body_prefix() noexcept
    {
        body_ = {};
    }

    // Тело снято мимо разбора: следующим байтом он ждёт завершающий ноль.
    void body_taken(std::uint64_t size) noexcept
    {
        external_body_ = size;
        hook_.set(std::uint64_t{0});
    }

    std::uint64_t external_body() const noexcept
    {
        return external_body_;
    }

    // Адрес за последним целым кадром последнего feed; nullptr, если кадр не закончился.
    const char* frames_end() const noexcept
    {
        return last_end_ ? last_end_ + 1 : nullptr;
    }

    // Текст ошибки либо nullptr. handler(const basic_reader&) вызывается на каждый целый кадр.
    template<class H>
    const char* feed(const char* data, std::size_t size, H&& handler)
    {
        deliver_head_ = nullptr;
        return run(data, size, handler);
    }

    // То же, и head(const basic_reader&) сразу по окончании заголовков, ещё без тела: можно создать очередь,
    // выбрать, куда пойдёт тело, отказать по длине. Этот кадр дойдёт до handler позже, возможно в другом feed.
    template<class H, class G>
    const char* feed(const char* data, std::size_t size, H&& handler, G&& head)
    {
        using head_fn = std::remove_reference_t<G>;
        head_handler_ = const_cast<std::remove_const_t<head_fn>*>(&head);
        deliver_head_ = [](void* h, const basic_reader& self) {
            (*static_cast<head_fn*>(h))(self);
        };
        return run(data, size, handler);
    }

private:
    template<class H>
    const char* run(const char* data, std::size_t size, H&& handler)
    {
        using fn = std::remove_reference_t<H>;
        begin_ = data;
        end_ = data + size;
        handler_ = const_cast<std::remove_const_t<fn>*>(&handler);
        last_end_ = nullptr;
        deliver_ = [](void* h, const basic_reader& self) {
            (*static_cast<fn*>(h))(self);
        };
        const auto done = parser_.run(hook_, data, size);
        if (done != size || !hook_.ok())
            return "invalid frame";
        spill_all();
        return nullptr;
    }
};

using server_reader = basic_reader<server_traits>;
using client_reader = basic_reader<client_traits>;

} // namespace stomplay
