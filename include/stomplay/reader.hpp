// Читатель кадров поверх stomptalk v200: разметка потока на кадры, команда, заголовки, тело.
// Пока кадр лежит во входном буфере, всё это ссылки на него. Разорванный между чтениями кадр и раскодированные
// элементы копируются в свой буфер. Читатель сервера и читатель клиента отличаются только набором команд.
#pragma once

#include "stomplay/header.hpp"

#include <stomptalk/method.hpp>
#include <stomptalk/parser.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace stomplay {

// Порог трубы и пределы. По умолчанию пределов нет: так читатель вёл себя раньше.
struct reader_options
{
    // Тело с объявленной длиной от этого размера можно снимать мимо разбора: big_body_left().
    std::uint64_t pipe_body{32 * 1024};
    // Объявленная длина больше этой: отказ сразу после шапки, до первого байта тела.
    std::uint64_t max_body{std::numeric_limits<std::uint64_t>::max()};
    // Сколько байт тела держит сам читатель, во входном буфере и в арене; касается и тела без content-length.
    // Должно быть не меньше размера чтения: начало большого тела попадает в разбор раньше, чем его заберут.
    std::uint64_t max_memory_body{std::numeric_limits<std::uint64_t>::max()};
    // Начало большого тела в конце feed не копируется в арену, а остаётся ссылкой на входной буфер. До следующего
    // feed его надо забрать (drop_body_prefix после записи в трубу) или отложить (hold_body).
    bool borrow_prefix{false};
    // Новые поля добавляются только в конец: позиционная запись {pipe_body, max_body, max_memory_body, borrow_prefix}
    // у пользователей библиотеки должна сохранять смысл.
    // Тело без content-length: его длину заранее не узнать и в трубу не увести, поэтому свой предел.
    std::uint64_t max_unsized_body{std::numeric_limits<std::uint64_t>::max()};
    // Число заголовков в кадре.
    std::size_t max_headers{65536};
    // Шапка кадра в исходных байтах: от первого байта команды до конца пустой строки, вместе с переводами строк
    // и экранированием. Проверяется по мере получения; превышение замечается не позже конца текущего feed.
    std::uint64_t max_head_bytes{std::numeric_limits<std::uint64_t>::max()};
};

static_assert(reader_options{1, 2, 3, true}.borrow_prefix && reader_options{1, 2, 3, true}.max_memory_body == 3
        && reader_options{1, 2, 3, true}.max_unsized_body == std::numeric_limits<std::uint64_t>::max(),
    "прежняя позиционная запись reader_options должна значить то же");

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
    // Кусок кадра: во входном буфере — адрес, в арене — смещение (оно переживает её перераспределение).
    // Длина в полном слове: запись с 32-битной длиной рядом с флагами (поле в 32 байта) по замеру клиента
    // на 3,5 % медленнее.
    struct item
    {
        union
        {
            const char* ptr{};
            std::size_t off;
        };
        std::size_t size{};
        bool in_arena{};
        // Только у ключа: ключ или значение пришли из буфера парсера, то есть раскодированы или разорваны.
        bool decoded{};

        static item input(const char* at, std::size_t size) noexcept
        {
            item s;
            s.ptr = at;
            s.size = size;
            return s;
        }

        static item arena(std::size_t off, std::size_t size) noexcept
        {
            item s;
            s.off = off;
            s.size = size;
            s.in_arena = true;
            return s;
        }
    };

    struct field
    {
        item key, val;
    };

    using hook_type = stomptalk::parser_hook<basic_reader>;
    friend hook_type;

    reader_options options_{};
    stomptalk::parser<basic_reader> parser_{};
    hook_type hook_{*this};
    std::vector<field> fields_{};
    std::string arena_{};
    item body_{};
    // Тело снято мимо разбора прямо в трубу: разбор видит только его длину.
    std::uint64_t external_body_{};
    // Шапка кончилась, разбор внутри тела (даже если ни одного байта тела ещё не было).
    bool in_body_{};
    // Идёт кадр: от его первого байта до возврата из обработчика готового кадра.
    bool in_frame_{};
    // Тело начали снимать мимо разбора: пока оно не снято целиком, feed запрещён.
    bool external_{};
    // Начало тела ссылается на входной буфер прошлого feed: его надо забрать или отложить.
    bool borrowed_{};
    // Своя причина отказа; без неё ошибка разбора.
    const char* error_{};
    // Шапка ещё идёт: сколько её байт пришло в прошлых feed и откуда она продолжается в текущем.
    bool in_head_{};
    // Кадр без экранирования заголовков (CONNECT, CONNECTED): токен из буфера парсера не считается раскодированным.
    bool raw_headers_{};
    std::uint64_t head_bytes_{};
    const char* head_from_{};
    command cmd_{command::other};
    stomptalk_method method_{st_method_unknown};
    const char* begin_{};
    std::size_t input_size_{};
    const char* last_end_{};
    void (*deliver_)(void*, const basic_reader&){};
    void* handler_{};
    void (*deliver_head_)(void*, const basic_reader&){};
    void* head_handler_{};

    // Диапазон целиком лежит во входном буфере текущего feed. Сравнение через целые: адрес может быть из другого
    // объекта (буфер парсера), а порядок таких указателей оператор < не определяет.
    bool in_input(const char* p, std::size_t size) const noexcept
    {
        const auto begin = reinterpret_cast<std::uintptr_t>(begin_);
        const auto at = reinterpret_cast<std::uintptr_t>(p);
        return at >= begin && at - begin <= input_size_ && size <= input_size_ - (at - begin);
    }

    // Токен во входном буфере остаётся ссылкой, из буфера парсера копируется в арену. Проверка одна на токен:
    // её же итог говорит, раскодирован ли токен.
    item keep(const char* at, std::size_t size, bool in)
    {
        if (in) [[likely]]
            return item::input(at, size);
        const auto off = arena_.size();
        arena_.append(at, size);
        return item::arena(off, size);
    }

    item spill(item s)
    {
        if (s.in_arena)
            return s;
        const auto off = arena_.size();
        if (s.size)
            arena_.append(s.ptr, s.size);
        auto moved = item::arena(off, s.size);
        moved.decoded = s.decoded;
        return moved;
    }

    std::string_view text(item s) const noexcept
    {
        if (s.in_arena)
            return {arena_.data() + s.off, s.size};
        return {s.ptr, s.size};
    }

    header make_header(const field& f) const noexcept
    {
        // Во входном буфере и значение сразу за двоеточием: строка пришла целиком и без экранирования.
        const bool wire = !f.key.decoded && !f.key.in_arena && !f.val.in_arena && f.val.ptr == f.key.ptr + f.key.size + 1;
        return {text(f.key), text(f.val), f.key.decoded, wire};
    }

    void on_frame(hook_type&, const char* frame_start) noexcept
    {
        in_head_ = true;
        head_bytes_ = 0;
        head_from_ = frame_start;
        fields_.clear();
        arena_.clear();
        body_ = {};
        external_body_ = 0;
        in_body_ = false;
        external_ = false;
        in_frame_ = true;
        raw_headers_ = false;
        method_ = st_method_unknown;
        cmd_ = command::other;
    }

    void refuse(hook_type& hook, const char* why) noexcept
    {
        error_ = why;
        hook.set(stomptalk_error_too_big);
    }

    void on_method(hook_type&, const char* at, std::size_t size) noexcept
    {
        const auto method = stomptalk::method_from(at, size);
        // CONNECT и CONNECTED идут без экранирования (STOMP 1.2): их значения буквальные, повторно экранировать нельзя.
        raw_headers_ = method == st_method_connect || method == st_method_connected;
        method_ = method;
        cmd_ = Traits::from(method);
    }

    void on_hdr_key(hook_type& hook, const char* at, std::size_t size) noexcept
    {
        if (fields_.size() == options_.max_headers) [[unlikely]]
        {
            refuse(hook, "too many headers");
            return;
        }
        const bool in = in_input(at, size);
        auto key = keep(at, size, in);
        key.decoded = !in && !raw_headers_;
        fields_.push_back({key, {}});
    }

    void on_hdr_val(hook_type&, const char* at, std::size_t size) noexcept
    {
        auto& f = fields_.back();
        const bool in = in_input(at, size);
        f.val = keep(at, size, in);
        if (!in && !raw_headers_) [[unlikely]]
            f.key.decoded = true;
    }

    void on_head(hook_type& hook, const char* at) noexcept
    {
        in_body_ = true;
        in_head_ = false;
        if (head_bytes_ + static_cast<std::uint64_t>(at - head_from_) > options_.max_head_bytes) [[unlikely]]
        {
            refuse(hook, "head too large");
            return;
        }
        // Отказ по объявленной длине: ни одного байта тела ещё не прочитано.
        if (hook.has_content_length() && hook.content_length() > options_.max_body) [[unlikely]]
        {
            refuse(hook, "body too large");
            return;
        }
        if (deliver_head_)
            deliver_head_(head_handler_, *this);
    }

    void on_body(hook_type& hook, const void* data, std::size_t size) noexcept
    {
        auto at = static_cast<const char*>(data);
        in_body_ = true;
        // body_.size не больше предела: проверено при каждом прошлом куске, вычитание не переполняется.
        if (size > options_.max_memory_body - body_.size) [[unlikely]]
        {
            refuse(hook, "body too large");
            return;
        }
        // Тело без объявленной длины всё лежит в body_: мимо разбора его не снимают.
        if (!hook.has_content_length() && size > options_.max_unsized_body - body_.size) [[unlikely]]
        {
            refuse(hook, "body too large");
            return;
        }
        if (!body_.size && in_input(at, size))
        {
            body_ = item::input(at, size);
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
        in_body_ = false;
        external_ = false;
        in_frame_ = false;
    }

    // Кадр не закончился: входной буфер будет перезаписан следующим чтением. Начало большого тела при borrow_prefix
    // остаётся ссылкой: вызывающий заберёт его в трубу без копии в арену.
    void spill_all()
    {
        for (auto& f : fields_)
        {
            f.key = spill(f.key);
            f.val = spill(f.val);
        }
        if (options_.borrow_prefix && body_.size && !body_.in_arena && big_body_left())
        {
            borrowed_ = true;
            return;
        }
        body_ = spill(body_);
    }

public:
    basic_reader() = default;

    explicit basic_reader(const reader_options& options) noexcept
        : options_(options)
    {}

    // hook_ ссылается на *this, а буфер парсера — на собственный массив: копия или перенос указывали бы в оригинал.
    basic_reader(const basic_reader&) = delete;
    basic_reader& operator=(const basic_reader&) = delete;

    const reader_options& options() const noexcept
    {
        return options_;
    }

    command cmd() const noexcept
    {
        return cmd_;
    }

    // Заголовки кадра идут без экранирования (CONNECT, CONNECTED): значения буквальные.
    bool raw_headers() const noexcept
    {
        return raw_headers_;
    }

    // Команда, как её распознал stomptalk: для тех, которых нет в command (ACK, NACK, BEGIN, COMMIT, ABORT).
    stomptalk_method method() const noexcept
    {
        return method_;
    }

    template<class F>
    void each_header(F&& fn) const
    {
        for (const auto& f : fields_)
            fn(make_header(f));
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
                return make_header(f);
            }
        }
        if (found)
            *found = false;
        return {};
    }

    // То же по имени из списка: reader.find(header::receipt_id). Имя сравнивается без вызова memcmp.
    template<detail::fixed_name Name, bool Writable>
    header find(named<Name, Writable> name, bool* found = nullptr) const noexcept
    {
        for (const auto& f : fields_)
        {
            const auto h = make_header(f);
            if (h.is(name))
            {
                if (found)
                    *found = true;
                return h;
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
    // Считается и сразу после шапки, когда ни одного байта тела ещё не прочитано.
    std::uint64_t big_body_left(std::uint64_t threshold) const noexcept
    {
        return in_body_ && hook_.has_content_length() && hook_.content_length() >= threshold
            ? hook_.content_left() : 0;
    }

    // То же с порогом из reader_options.
    std::uint64_t big_body_left() const noexcept
    {
        return big_body_left(options_.pipe_body);
    }

    // Объявленная длина текущего кадра; nullopt, если content-length нет или кадр не идёт (между кадрами и после
    // возврата из обработчика готового кадра). Объявленный ноль отличается от отсутствия.
    std::optional<std::uint64_t> declared_length() const noexcept
    {
        if (!in_frame_ || !hook_.has_content_length())
            return std::nullopt;
        return hook_.content_length();
    }

    // Сколько байт тела с объявленной длиной ещё не прошло ни через разбор, ни мимо него.
    std::uint64_t body_left() const noexcept
    {
        return in_body_ && hook_.has_content_length() ? hook_.content_left() : 0;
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

    // Начало тела, которое уже попало в разбор, забрал вызывающий: оно считается снятым мимо разбора.
    // С этого вызова тело снимается мимо разбора: следующий feed возможен, только когда снято всё
    // (consume_external до body_left() == 0 или body_taken).
    // Только для тела с объявленной длиной (big_body_left() != 0). У тела без content-length конец находит разбор,
    // снять его мимо разбора нельзя: вызов ничего не делает, и предел max_unsized_body так не обойти.
    void drop_body_prefix() noexcept
    {
        if (!hook_.has_content_length()) [[unlikely]]
            return;
        external_body_ += body_.size;
        body_ = {};
        borrowed_ = false;
        external_ = true;
    }

    // Начало тела забрать сейчас нельзя (нет труб): копия в арену, входной буфер можно переиспользовать. Пока начало
    // не забрано, тело можно и дочитать в память обычным feed.
    void hold_body()
    {
        body_ = spill(body_);
        borrowed_ = false;
    }

    // n байт тела сняты мимо разбора. Начало тела к этому времени забрано. Когда снято всё, разбор ждёт
    // завершающий ноль, а кадр придёт с external_body(), равным объявленной длине.
    // false: снимать нечего, начало не забрано или n больше остатка; ничего не изменилось.
    bool consume_external(std::uint64_t n) noexcept
    {
        if (!in_body_ || !hook_.has_content_length() || body_.size || n > hook_.content_left())
            return false;
        hook_.set(hook_.content_left() - n);
        external_body_ += n;
        external_ = true;
        return true;
    }

    // Прежний вызов: всё тело size байт снято мимо разбора, начало уже забрано.
    void body_taken(std::uint64_t size) noexcept
    {
        external_body_ = size;
        external_ = true;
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
        // Ни один кадр в этом вызове ещё не закончился, в том числе при отказах ниже.
        last_end_ = nullptr;
        // Заимствованное начало тела ссылалось на прошлый входной буфер: его байты уже не восстановить.
        if (borrowed_) [[unlikely]]
            return "body prefix not taken";
        // Часть тела уже снята мимо разбора: остаток нельзя отдавать разбору, иначе кадр пришёл бы с телом из двух
        // частей. Вход не тронут, состояние не изменилось: после consume_external вызов можно повторить.
        if (external_ && hook_.content_left()) [[unlikely]]
            return "external body not taken";
        using fn = std::remove_reference_t<H>;
        begin_ = data;
        input_size_ = size;
        // Шапка началась в прошлом feed: в этом она продолжается с начала входа.
        if (in_head_)
            head_from_ = data;
        handler_ = const_cast<std::remove_const_t<fn>*>(&handler);
        deliver_ = [](void* h, const basic_reader& self) {
            (*static_cast<fn*>(h))(self);
        };
        const auto done = parser_.run(hook_, data, size);
        if (done != size || !hook_.ok())
            return error_ ? error_ : "invalid frame";
        if (in_head_)
        {
            // Шапка не закончилась: её байты из этого входа идут в счёт. Отказ необратим, как и ошибка разбора.
            head_bytes_ += static_cast<std::uint64_t>(data + size - head_from_);
            if (head_bytes_ > options_.max_head_bytes) [[unlikely]]
            {
                refuse(hook_, "head too large");
                return error_;
            }
            // Длина уже объявлена, а шапка не закончилась: отказ не ждёт пустой строки.
            if (hook_.has_content_length() && hook_.content_length() > options_.max_body) [[unlikely]]
            {
                refuse(hook_, "body too large");
                return error_;
            }
        }
        spill_all();
        return nullptr;
    }
};

using server_reader = basic_reader<server_traits>;
using client_reader = basic_reader<client_traits>;

} // namespace stomplay
