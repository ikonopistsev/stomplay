// Читатели и генераторы кадров: кадры, разрыв между чтениями на любом байте, экранирование, тела с нулями, снятие тела мимо разбора.
#include "stomplay/reader.hpp"
#include "stomplay/server.hpp"
#include "stomplay/server_session.hpp"
#include "stomplay/writer.hpp"

#include <algorithm>
#include <concepts>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

using namespace stomplay;
using namespace std::literals;

// Две формы имени из одного объявления и начала служебных кадров, собранные при компиляции.
static_assert(header::receipt_id.text() == "receipt-id");
static_assert(header::receipt_id.line() == "\nreceipt-id:");
static_assert(header::content_length.line() == "\ncontent-length:");
static_assert(detail::content_length_key == "content-length:");
static_assert(detail::connected_head.view() == "CONNECTED\nversion:1.2\nserver:stompd\nheart-beat:0,0\nsession:0x");
static_assert(detail::receipt_head.view() == "RECEIPT\nreceipt-id:");
static_assert(detail::error_head.view() == "ERROR\nmessage:");
static_assert(detail::send_head.view() == "SEND\ndestination:");
static_assert(detail::message_head.view() == "MESSAGE\nsubscription:");
static_assert(detail::empty_body_end.view() == "\ncontent-length:0\n\n\0"sv);
static_assert(name_is("ack", header::ack) && !name_is("acc", header::ack) && !name_is("ack2", header::ack));

static_assert(!std::is_copy_constructible_v<server_reader> && !std::is_move_constructible_v<server_reader>
        && !std::is_copy_assignable_v<client_reader> && !std::is_move_assignable_v<client_reader>,
    "читатель ссылается сам на себя: ни копии, ни переноса");

static void check(bool ok, const char* what)
{
    if (!ok)
    {
        std::fprintf(stderr, "СБОЙ: %s\n", what);
        std::exit(1);
    }
}

// Счётчик выделений памяти: обычный путь кадра выделять не должен.
static std::size_t g_allocations = 0;

void* operator new(std::size_t size)
{
    ++g_allocations;
    if (void* p = std::malloc(size ? size : 1))
        return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

// Простейший буфер записи: следит, чтобы генератор не вышел за запрошенное.
struct test_out
{
    std::string data{};
    std::size_t reserved{};

    char* reserve(std::size_t size)
    {
        reserved = size;
        const auto at = data.size();
        data.resize(at + size);
        return data.data() + at;
    }

    void commit(std::size_t size)
    {
        check(size <= reserved, "генератор вышел за резерв");
        data.resize(data.size() - reserved + size);
        reserved = 0;
    }
};

template<class Reader>
struct parsed
{
    typename Reader::command cmd;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

template<class Reader>
static std::vector<parsed<Reader>> read_all(std::string_view wire, std::size_t step)
{
    Reader reader;
    std::vector<parsed<Reader>> rc;
    const auto on_frame = [&](const Reader& r) {
        parsed<Reader> p{r.cmd(), {}, std::string(r.body())};
        r.each_header([&](const header& h) { p.headers.emplace_back(h.key, h.val); });
        rc.push_back(std::move(p));
    };
    // Каждый кусок в своей памяти, которая потом затирается: так ловятся ссылки на чужой буфер.
    std::string piece;
    for (std::size_t at = 0; at < wire.size(); at += step)
    {
        const auto part = wire.substr(at, step);
        piece.assign(part);
        const auto* error = reader.feed(piece.data(), piece.size(), on_frame);
        check(!error, "разбор корректного потока");
        piece.assign(piece.size(), '\xee');
    }
    return rc;
}

static std::string value_of(const std::vector<std::pair<std::string, std::string>>& headers, std::string_view key)
{
    for (const auto& [k, v] : headers)
        if (k == key)
            return v;
    return "<нет>";
}

static void test_client_reader_every_split()
{
    const auto body = std::string("a\0b\0c", 5);
    std::string wire;
    wire += "CONNECTED\nversion:1.2\nsession:0x1\n\n"sv;
    wire.push_back('\0');
    wire += "RECEIPT\nreceipt-id:r1\n\n"sv;
    wire.push_back('\0');
    wire += "MESSAGE\nsubscription:s\ndestination:/queue/a\\cb\nmessage-id:7\nx-stream-offset:42\ncontent-length:5\n\n"sv;
    wire += body;
    wire.push_back('\0');
    wire += "ERROR\nmessage:bad\ncontent-length:0\n\n"sv;
    wire.push_back('\0');

    for (std::size_t step = 1; step <= wire.size(); ++step)
    {
        const auto frames = read_all<client_reader>(wire, step);
        check(frames.size() == 4, "клиент: число кадров");
        check(frames[0].cmd == client_command::connected, "CONNECTED");
        check(value_of(frames[0].headers, "version") == "1.2", "версия");
        check(frames[1].cmd == client_command::receipt && value_of(frames[1].headers, "receipt-id") == "r1", "RECEIPT");
        check(frames[2].cmd == client_command::message, "MESSAGE");
        check(value_of(frames[2].headers, "destination") == "/queue/a:b", "раскодирование заголовка");
        check(value_of(frames[2].headers, "x-stream-offset") == "42", "смещение стрима");
        check(frames[2].body == body, "тело с нулями");
        check(frames[3].cmd == client_command::error && value_of(frames[3].headers, "message") == "bad", "ERROR");
    }
}

// Сервер присылает перевод строки как heart-beat между кадрами.
static void test_client_reader_heartbeat()
{
    std::string wire = "\n\nRECEIPT\nreceipt-id:1\n\n"s;
    wire.push_back('\0');
    wire += "\n"sv;
    wire += "RECEIPT\nreceipt-id:2\n\n"sv;
    wire.push_back('\0');
    wire += "\n"sv;
    for (std::size_t step = 1; step <= wire.size(); ++step)
    {
        const auto frames = read_all<client_reader>(wire, step);
        check(frames.size() == 2, "heart-beat между кадрами");
        check(value_of(frames[1].headers, "receipt-id") == "2", "кадр после heart-beat");
    }
}

static void test_commands_by_side()
{
    std::string wire = "SEND\ndestination:q\n\nx"s;
    wire.push_back('\0');
    const auto server = read_all<server_reader>(wire, wire.size());
    check(server.size() == 1 && server[0].cmd == server_command::send && server[0].body == "x", "сервер: SEND без длины");
    const auto client = read_all<client_reader>(wire, wire.size());
    check(client.size() == 1 && client[0].cmd == client_command::other, "клиент: чужая команда");
    std::string message = "MESSAGE\nmessage-id:1\n\n"s;
    message.push_back('\0');
    check(read_all<server_reader>(message, message.size())[0].cmd == server_command::other, "сервер: чужая команда");
}

static void test_find()
{
    std::string wire = "MESSAGE\nk:first\nk:second\nother:v\n\n"s;
    wire.push_back('\0');
    client_reader reader;
    bool seen = false;
    const auto on_frame = [&](const client_reader& r) {
        seen = true;
        bool found = false;
        check(r.find("k", &found).val == "first" && found, "действует первый заголовок");
        r.find("none", &found);
        check(!found, "нет такого заголовка");
    };
    check(!reader.feed(wire.data(), wire.size(), on_frame) && seen, "поиск заголовка");
}

static void test_invalid()
{
    std::string wire = "RECEIPT\nreceipt-id:1\ncontent-length:1\n\nxy"s;
    wire.push_back('\0');
    client_reader reader;
    const auto* error = reader.feed(wire.data(), wire.size(), [](const client_reader&) {});
    check(error != nullptr, "неверный завершающий байт");
}

// Большое тело: разбор останавливается на нём, вызывающий снимает его мимо, разбор ждёт ноль.
static void test_external_body()
{
    client_reader reader;
    const auto body_size = std::size_t{100000};
    std::string head = "MESSAGE\nmessage-id:1\ncontent-length:" + std::to_string(body_size) + "\n\nabc";
    bool done = false;
    const auto on_frame = [&](const client_reader& r) {
        done = true;
        check(r.external_body() == body_size, "длина снятого тела");
        check(r.cmd() == client_command::message, "команда снятого кадра");
        check(r.find("message-id").val == "1", "заголовок после снятия тела");
        check(r.body().empty(), "снятое тело не в разборе");
    };
    check(!reader.feed(head.data(), head.size(), on_frame), "начало большого кадра");
    check(!done, "кадр ещё не закончен");
    check(reader.big_body_left(1000) == body_size - 3, "сколько снимать");
    check(reader.big_body_left(1000000) == 0, "порог не пройден");
    check(reader.body() == "abc", "начало тела");
    check(reader.body_over(1000) && !reader.body_over(1000000), "предел тела");
    reader.drop_body_prefix();
    reader.body_taken(body_size);
    const std::string tail(1, '\0');
    check(!reader.feed(tail.data(), tail.size(), on_frame) && done, "завершающий ноль");

    // Следующий кадр идёт как обычно.
    done = false;
    std::string next = "RECEIPT\nreceipt-id:9\n\n"s;
    next.push_back('\0');
    const auto on_next = [&](const client_reader& r) {
        done = true;
        check(r.external_body() == 0 && r.find("receipt-id").val == "9", "кадр после большого");
    };
    check(!reader.feed(next.data(), next.size(), on_next) && done, "разбор после большого кадра");
}

static void test_write_header()
{
    const std::string key = "x:name";
    const std::string val = "a\rb\nc\\d";
    const std::vector<field> fields{{"destination", "/q"}, {key, val}, {"x-empty", {}}};
    test_out out;
    out.data = "SEND";
    for (auto h : fields)
        write_header(out, h.key, h.val);
    check(out.data == "SEND\ndestination:/q\nx\\cname:a\\rb\\nc\\\\d\nx-empty:", "динамические поля по одному");

    test_out raw;
    raw.data = "CONNECT";
    write_header(raw, "login", "a:b\\c", escaping::off);
    check(raw.data == "CONNECT\nlogin:a:b\\c", "буквальный заголовок CONNECT");

    const auto before = out.data;
    for (auto h : {field{"", "v"}, field{"x\0y"sv, "v"}, field{"x", "v\0z"sv}})
    {
        bool rejected = false;
        try { write_header(out, h.key, h.val); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected && out.data == before, "ошибка до изменения выходного буфера");
    }
}

static void test_writer_roundtrip_client_frames()
{
    test_out out;
    const auto body = std::string("x\0y", 3);
    write_connect(out, "/vhost:1", "user", "pa:ss");
    write_subscribe(out, "/queue/a:b", "s\n1", "client-individual", "r1", "100", "next");
    write_unsubscribe(out, "s1", "r2");
    write_send(out, "/queue/q", body, "r3");
    write_send(out, "/queue/q", {});
    write_disconnect(out, "r4");
    write_disconnect(out);
    for (std::size_t step : {std::size_t{1}, std::size_t{7}, out.data.size()})
    {
        const auto f = read_all<server_reader>(out.data, step);
        check(f.size() == 7, "генератор клиента: число кадров");
        check(f[0].cmd == server_command::connect, "CONNECT");
        // В CONNECT экранирования нет, двоеточие в значении остаётся.
        check(value_of(f[0].headers, "passcode") == "pa:ss", "пароль без экранирования");
        check(value_of(f[0].headers, "host") == "/vhost:1", "host без экранирования");
        check(f[1].cmd == server_command::subscribe, "SUBSCRIBE");
        check(value_of(f[1].headers, "destination") == "/queue/a:b", "экранирование destination");
        check(value_of(f[1].headers, "id") == "s\n1", "экранирование перевода строки");
        check(value_of(f[1].headers, "x-stream-offset") == "next", "x-stream-offset");
        check(f[2].cmd == server_command::unsubscribe && value_of(f[2].headers, "receipt") == "r2", "UNSUBSCRIBE");
        check(f[3].cmd == server_command::send && f[3].body == body, "SEND с нулями в теле");
        check(value_of(f[3].headers, "content-length") == "3", "длина тела");
        check(f[4].body.empty() && value_of(f[4].headers, "content-length") == "<нет>", "SEND без тела");
        check(value_of(f[4].headers, "receipt") == "<нет>", "пустой заголовок не пишется");
        check(f[5].cmd == server_command::disconnect && value_of(f[5].headers, "receipt") == "r4", "DISCONNECT");
        check(f[6].cmd == server_command::disconnect, "DISCONNECT без квитанции");
    }
}

static void test_writer_roundtrip_server_frames()
{
    test_out out;
    write_connected(out, 0xabc);
    write_receipt(out, "r\\c1");
    write_error(out, "store body failed");
    write_error(out, "bad", "r2");
    write_ack(out, "a1");
    for (std::size_t step : {std::size_t{1}, std::size_t{5}, out.data.size()})
    {
        const auto f = read_all<client_reader>(out.data, step);
        check(f.size() == 5, "генератор сервера: число кадров");
        check(f[0].cmd == client_command::connected && value_of(f[0].headers, "session") == "0xabc", "CONNECTED");
        check(f[1].cmd == client_command::receipt && value_of(f[1].headers, "receipt-id") == "r:1", "квитанция в проводном виде");
        check(f[2].cmd == client_command::error && value_of(f[2].headers, "message") == "store body failed", "ERROR");
        check(f[3].cmd == client_command::error && value_of(f[3].headers, "receipt-id") == "r2", "ERROR с квитанцией");
        check(f[4].cmd == client_command::other, "ACK у клиента чужой");
    }
}

// Шапка большого кадра: тело дописывается отдельно, как трубой.
static void test_write_head()
{
    test_out out;
    const std::string body(70000, 'z');
    write_head(out, "SEND", {{"destination", "/queue/big"}, {"receipt", "r"}}, body.size());
    const auto head = out.data;
    std::string wire = head + body;
    wire.push_back('\0');
    const auto f = read_all<server_reader>(wire, 4096);
    check(f.size() == 1 && f[0].cmd == server_command::send, "большой кадр");
    check(f[0].body == body, "тело большого кадра");
    check(value_of(f[0].headers, "content-length") == std::to_string(body.size()), "длина большого кадра");
}

// Заголовки готовы раньше тела: ровно один вызов на кадр при любом разрыве потока, и заголовки уже видны.
static void test_on_head()
{
    std::string wire = "MESSAGE\nmessage-id:7\ncontent-length:3\n\nabc"s;
    wire.push_back('\0');
    wire += "RECEIPT\r\nreceipt-id:9\r\n\r\n"sv;
    wire.push_back('\0');
    wire += "CONNECTED\n\n"sv;
    wire.push_back('\0');
    for (std::size_t step = 1; step <= wire.size(); ++step)
    {
        client_reader reader;
        std::vector<std::string> events;
        const auto on_frame = [&](const client_reader& r) { events.push_back("кадр " + std::string(r.body())); };
        const auto on_head = [&](const client_reader& r) {
            events.push_back("шапка " + std::string(r.find("message-id").val) + std::string(r.find("receipt-id").val));
            check(r.body().empty(), "тело ещё не начато");
        };
        std::string piece;
        for (std::size_t at = 0; at < wire.size(); at += step)
        {
            piece.assign(wire.substr(at, step));
            check(!reader.feed(piece.data(), piece.size(), on_frame, on_head), "разбор с шапкой");
            piece.assign(piece.size(), '\xee');
        }
        check(events == std::vector<std::string>{"шапка 7", "кадр abc", "шапка 9", "кадр ", "шапка ", "кадр "}, "порядок событий шапки");
    }
    // Без второго обработчика всё по-прежнему.
    client_reader reader;
    int frames = 0;
    check(!reader.feed(wire.data(), wire.size(), [&](const client_reader&) { ++frames; }) && frames == 3, "разбор без шапки");
}

static void test_forward()
{
    std::string wire = "MESSAGE\nsubscription:s\ndestination:/queue/a\nmessage-id:7\nx-app:a\\cb\ncontent-length:3\n\nabc"s;
    wire.push_back('\0');
    client_reader reader;
    test_out out;
    const auto skip = [](std::string_view key) { return key == "subscription" || key == "destination" || key == "message-id"; };
    check(!reader.feed(wire.data(), wire.size(), [&](const client_reader& r) {
        write_forward(out, "SEND", {{"destination", "/queue/b"}, {"receipt", "r1"}}, r, skip, r.body());
        write_forward_head(out, "SEND", {{"destination", "/queue/c"}}, r, skip, 2);
    }), "перекладка");
    out.data += "xy"sv;
    out.data.push_back('\0');
    const auto f = read_all<server_reader>(out.data, 3);
    check(f.size() == 2, "перекладка: число кадров");
    check(f[0].cmd == server_command::send && f[0].body == "abc", "перекладка: тело");
    check(value_of(f[0].headers, "destination") == "/queue/b", "перекладка: новое назначение");
    check(value_of(f[0].headers, "x-app") == "a:b", "перекладка: заголовок приложения");
    check(value_of(f[0].headers, "subscription") == "<нет>" && value_of(f[0].headers, "message-id") == "<нет>", "перекладка: служебное убрано");
    check(value_of(f[0].headers, "content-length") == "3", "перекладка: длина");
    check(f[1].body == "xy" && value_of(f[1].headers, "content-length") == "2" && value_of(f[1].headers, "destination") == "/queue/c", "перекладка шапки");
}

// Пределы: объявленная длина отклоняется сразу после шапки, тело в памяти не растёт сверх max_memory_body,
// в том числе без content-length.
static void test_limits()
{
    const auto none = [](const server_reader&) {};
    {
        server_reader reader({.max_body = 1000});
        const std::string head = "SEND\ndestination:q\ncontent-length:1001\n\n";
        const auto* error = reader.feed(head.data(), head.size(), none);
        check(error && error == "body too large"sv, "объявленная длина сверх предела: отказ без тела");
    }
    {
        server_reader reader({.max_body = 1000});
        std::string wire = "SEND\ndestination:q\ncontent-length:1000\n\n" + std::string(1000, 'x');
        wire.push_back('\0');
        int frames = 0;
        check(!reader.feed(wire.data(), wire.size(), [&](const server_reader&) { ++frames; }) && frames == 1, "длина ровно на пределе");
    }
    for (const auto limit : {std::size_t{1}, std::size_t{100}, std::size_t{4096}})
    {
        // Ровно на пределе проходит при любом разрыве, на байт больше отклоняется.
        for (const std::size_t extra : {std::size_t{0}, std::size_t{1}})
        {
            std::string wire = "SEND\ndestination:q\n\n" + std::string(limit + extra, 'x');
            wire.push_back('\0');
            for (const std::size_t step : {std::size_t{1}, std::size_t{7}, wire.size()})
            {
                server_reader reader({.max_memory_body = limit});
                const char* error = nullptr;
                int frames = 0;
                std::string piece;
                for (std::size_t at = 0; at < wire.size() && !error; at += step)
                {
                    piece.assign(wire.substr(at, step));
                    error = reader.feed(piece.data(), piece.size(), [&](const server_reader&) { ++frames; });
                }
                if (extra)
                    check(error && error == "body too large"sv && frames == 0, "тело без длины сверх предела");
                else
                    check(!error && frames == 1, "тело без длины на пределе");
            }
        }
    }
    {
        // Отказ необратим, как и ошибка разбора.
        server_reader reader({.max_memory_body = 4});
        std::string wire = "SEND\n\n12345";
        check(reader.feed(wire.data(), wire.size(), none) != nullptr, "отказ");
        std::string next = "SEND\n\nx"s;
        next.push_back('\0');
        check(reader.feed(next.data(), next.size(), none) != nullptr, "после отказа разбора нет");
    }
}

// Пределы шапки и тела без объявленной длины.
template<class Reader>
static const char* feed_steps(Reader& reader, std::string_view wire, std::size_t step, int& frames)
{
    std::string piece;
    for (std::size_t at = 0; at < wire.size(); at += step)
    {
        piece.assign(wire.substr(at, step));
        if (const auto* error = reader.feed(piece.data(), piece.size(), [&](const Reader&) { ++frames; }))
            return error;
        piece.assign(piece.size(), '\xee');
    }
    return nullptr;
}

static void test_head_and_unsized_limits()
{
    const std::string nul(1, '\0');
    // Шапка в исходных байтах: от команды до конца пустой строки, вместе с CRLF и экранированием.
    const std::vector<std::string> heads = {"SEND\ndestination:/q\nx-a:a\\cb\n\n"s, "SEND\r\ndestination:/q\r\nx-a:1\r\n\r\n"s, "DISCONNECT\n\n"s};
    for (const auto& head : heads)
    {
        // Перед кадром и между кадрами идут переводы строк (heart-beat): в шапку они не входят.
        const std::string wire = "\n\n" + head + "ab" + nul + "\n" + head + nul;
        for (std::size_t step = 1; step <= wire.size(); ++step)
        {
            server_reader exact({.max_head_bytes = head.size()});
            int frames = 0;
            check(!feed_steps(exact, wire, step, frames) && frames == 2, "шапка ровно на пределе проходит при любом разрыве");
            server_reader tight({.max_head_bytes = head.size() - 1});
            frames = 0;
            const auto* error = feed_steps(tight, wire, step, frames);
            check(error && error == "head too large"sv && frames == 0, "шапка на байт длиннее предела отклоняется");
        }
    }
    {
        // Шапка без конца: отказ не позже конца того feed, в котором предел превышен; дальше разбора нет.
        server_reader reader({.max_head_bytes = 64});
        const std::string start = "SEND\ndestination:/q\n";
        check(!reader.feed(start.data(), start.size(), [](const server_reader&) {}), "начало шапки");
        const std::string more = "x-long:" + std::string(100, 'v');
        const auto* error = reader.feed(more.data(), more.size(), [](const server_reader&) {});
        check(error && error == "head too large"sv, "незаконченная шапка сверх предела");
        check(reader.feed("\n\n", 2, [](const server_reader&) {}) != nullptr, "отказ необратим");
    }
    // Число заголовков.
    for (const std::size_t count : {std::size_t{3}, std::size_t{4}})
    {
        std::string wire = "SEND\n";
        for (std::size_t i = 0; i != count; ++i)
            wire += "h" + std::to_string(i) + ":v\n";
        wire += "\n" + nul;
        server_reader reader({.max_headers = 3});
        int frames = 0;
        const auto* error = feed_steps(reader, wire, wire.size(), frames);
        if (count == 3)
            check(!error && frames == 1, "заголовков ровно на пределе");
        else
            check(error && error == "too many headers"sv && frames == 0, "заголовков больше предела");
    }
    // Тело без content-length ограничено своим пределом; тело с объявленной длиной он не трогает.
    for (const std::size_t step : {std::size_t{1}, std::size_t{7}, std::size_t{4096}})
    {
        const std::string head = "SEND\ndestination:/q\n\n";
        server_reader exact({.max_unsized_body = 100});
        int frames = 0;
        check(!feed_steps(exact, head + std::string(100, 'x') + nul, step, frames) && frames == 1, "тело без длины на пределе");
        server_reader over({.max_unsized_body = 100});
        frames = 0;
        const auto* error = feed_steps(over, head + std::string(101, 'x') + nul, step, frames);
        check(error && error == "body too large"sv && frames == 0, "тело без длины сверх предела");
        server_reader sized({.max_unsized_body = 100});
        frames = 0;
        check(!feed_steps(sized, "SEND\ndestination:/q\ncontent-length:5000\n\n" + std::string(5000, 'x') + nul, step, frames) && frames == 1,
            "тело с объявленной длиной этим пределом не ограничено");
    }
}

// Объявленная длина: отсутствие и ноль различаются.
static void test_declared_length()
{
    server_reader reader;
    std::vector<std::optional<std::uint64_t>> seen;
    std::string wire = "SEND\n\nx"s;
    wire.push_back('\0');
    wire += "SEND\ncontent-length:0\n\n"sv;
    wire.push_back('\0');
    check(!reader.feed(wire.data(), wire.size(), [&](const server_reader& r) { seen.push_back(r.declared_length()); }), "разбор");
    check(seen.size() == 2 && !seen[0] && seen[1] && *seen[1] == 0, "нет длины и длина ноль");
}

// Чтение кончилось ровно на пустой строке: тело можно снимать мимо разбора целиком, без начала в памяти.
static void test_head_only_divert()
{
    client_reader reader({.pipe_body = 1000});
    const std::string head = "MESSAGE\nmessage-id:1\ncontent-length:100000\n\n";
    check(!reader.feed(head.data(), head.size(), [](const client_reader&) {}), "шапка");
    check(reader.big_body_left() == 100000 && reader.big_body_left(1000) == 100000, "увод с нулевым началом");
    check(reader.body().empty(), "в разборе тела нет");
}

// Как насос из ext/pipe.hpp: после каждого feed начало большого тела уходит в «трубу», остаток снимается мимо разбора
// кусками. Каждый разрыв потока, с заимствованием начала и с копией в арену.
static void test_pump_every_split()
{
    std::string body(70000, '\0');
    for (std::size_t i = 0; i != body.size(); ++i)
        body[i] = static_cast<char>(i * 7 % 251);
    std::string wire = "MESSAGE\nmessage-id:1\ncontent-length:70000\n\n" + body;
    wire.push_back('\0');
    wire += "RECEIPT\nreceipt-id:2\n\n"sv;
    wire.push_back('\0');
    const auto head_size = wire.find("\n\n") + 2;

    std::vector<std::size_t> steps;
    for (std::size_t s = 1; s <= head_size + 2; ++s)
        steps.push_back(s);
    for (const std::size_t s : {std::size_t{1000}, std::size_t{4096}, std::size_t{65536}, std::size_t{70100}})
        steps.push_back(s);

    for (const bool borrow : {false, true})
        for (const auto step : steps)
        {
            client_reader reader({.pipe_body = 32 * 1024, .borrow_prefix = borrow});
            std::string pipe;
            std::vector<std::string> events;
            const auto on_frame = [&](const client_reader& r) {
                if (r.cmd() == client_command::message)
                    events.push_back("message " + std::to_string(r.external_body()) + " body " + std::to_string(r.body().size()));
                else
                    events.push_back("receipt " + std::string(r.find("receipt-id").val));
            };
            std::string piece;
            std::size_t at = 0;
            while (at < wire.size())
            {
                piece.assign(wire.substr(at, step));
                at += piece.size();
                check(!reader.feed(piece.data(), piece.size(), on_frame), "разбор куска");
                if (const auto left = reader.big_body_left())
                {
                    const auto prefix = reader.body();
                    // С заимствованием начало указывает в этот кусок, без него лежит в арене.
                    check(prefix.empty() || borrow == (prefix.data() >= piece.data() && prefix.data() < piece.data() + piece.size()),
                        "где лежит начало тела");
                    pipe += prefix;
                    reader.drop_body_prefix();
                    // Остаток снимается кусками по 8000 байт, как splice при неполной трубе.
                    for (auto rest = left; rest;)
                    {
                        const auto n = std::min<std::uint64_t>(rest, 8000);
                        pipe.append(wire, at, static_cast<std::size_t>(n));
                        check(reader.consume_external(n), "снятие куска");
                        at += static_cast<std::size_t>(n);
                        rest -= n;
                    }
                    check(!reader.consume_external(1), "сверх остатка не снимается");
                }
                piece.assign(piece.size(), '\xee');
            }
            check(events.size() == 2, "два кадра");
            if (step >= wire.size() - 30)
                // Кадр целиком в одном чтении: тело в памяти, путь данных прежний.
                check(events[0] == "message 0 body 70000" && pipe.empty(), "тело целиком в чтении");
            else
            {
                check(events[0] == "message 70000 body 0", "тело мимо разбора");
                check(pipe == body, "тело в трубе");
            }
            check(events[1] == "receipt 2", "кадр после большого");
        }
}

// Заимствованное начало: не забрали — следующий feed отказывает; отложили — копия переживает перезапись буфера.
static void test_borrow_hold()
{
    const std::string wire = "MESSAGE\nmessage-id:1\ncontent-length:50000\n\n" + std::string(20000, 'b');
    {
        client_reader reader({.borrow_prefix = true});
        std::string piece = wire;
        check(!reader.feed(piece.data(), piece.size(), [](const client_reader&) {}), "начало кадра");
        const std::string more(10, 'b');
        const auto* error = reader.feed(more.data(), more.size(), [](const client_reader&) {});
        check(error && error == "body prefix not taken"sv, "начало не забрано");
    }
    {
        client_reader reader({.borrow_prefix = true});
        std::string piece = wire;
        check(!reader.feed(piece.data(), piece.size(), [](const client_reader&) {}), "начало кадра");
        reader.hold_body();
        piece.assign(piece.size(), '\xee');
        check(reader.body() == std::string(20000, 'b'), "отложенное начало цело");
        // Труб так и не дали: тело дочитывается в память, как без увода.
        const std::string rest = std::string(30000, 'b') + std::string(1, '\0');
        int frames = 0;
        check(!reader.feed(rest.data(), rest.size(), [&](const client_reader& r) {
            ++frames;
            check(r.body() == std::string(50000, 'b') && r.external_body() == 0, "тело целиком в памяти");
        }) && frames == 1, "кадр после hold_body");
    }
    {
        // consume_external до того, как забрано начало, ничего не меняет.
        client_reader reader;
        std::string piece = wire;
        check(!reader.feed(piece.data(), piece.size(), [](const client_reader&) {}), "начало кадра");
        check(!reader.consume_external(1), "начало не забрано: снимать нельзя");
        reader.drop_body_prefix();
        check(reader.body_left() == 30000 && reader.consume_external(30000) && reader.body_left() == 0, "снят весь остаток");
    }
}

// ---- шаг 2: writer ----

// Эталон: заголовки по одному, как писал detail::forward_head до склейки.
template<class Reader, class Skip>
static std::string headers_one_by_one(const Reader& r, Skip skip)
{
    std::string rc;
    r.each_header([&](const header& h) {
        if (h.key == "content-length" || skip(h.key))
            return;
        rc += h.decoded ? wire_text(h.key, true) : std::string(h.key);
        rc += ':';
        rc += h.decoded ? wire_text(h.val, true) : std::string(h.val);
        rc += '\n';
    });
    return rc;
}

// Эталон: копия склейки заголовков SEND из stomperd main.cpp (on_send), со своим набором служебных.
static bool broker_skips(std::string_view key)
{
    return key == "destination" || key == "receipt" || key == "ack" || key == "message-id" || key == "transaction"
        || key == "subscription" || key == "content-length";
}

static std::string broker_on_send_headers(const server_reader& f)
{
    std::string out(f.header_bound() + 32, '\0');
    char* p = out.data();
    const char* run = nullptr;
    const char* run_end = nullptr;
    f.each_header([&](const header& h) {
        if (broker_skips(h.key))
            return;
        if (h.decoded || h.val.data() != h.key.data() + h.key.size() + 1)
        {
            if (run)
            {
                p = put(p, {run, static_cast<std::size_t>(run_end - run)});
                *p++ = '\n';
                run = nullptr;
            }
            p = h.decoded ? put_escaped(p, h.key) : put(p, h.key);
            *p++ = ':';
            p = h.decoded ? put_escaped(p, h.val) : put(p, h.val);
            *p++ = '\n';
            return;
        }
        if (run && h.key.data() == run_end + 1)
        {
            run_end = h.val.data() + h.val.size();
            return;
        }
        if (run)
        {
            p = put(p, {run, static_cast<std::size_t>(run_end - run)});
            *p++ = '\n';
        }
        run = h.key.data();
        run_end = h.val.data() + h.val.size();
    });
    if (run)
    {
        p = put(p, {run, static_cast<std::size_t>(run_end - run)});
        *p++ = '\n';
    }
    out.resize(static_cast<std::size_t>(p - out.data()));
    return out;
}

template<class Reader, class Skip>
static std::string app_headers(const Reader& r, Skip skip)
{
    std::string out(app_headers_bound(r), '\0');
    const auto* end = put_app_headers(out.data(), r, skip);
    check(end <= out.data() + out.size(), "заголовки приложения в пределах оценки");
    out.resize(static_cast<std::size_t>(end - out.data()));
    return out;
}

// Признак wire: строка целиком во входном буфере текущего feed и без раскодирования.
static void test_header_wire_flag()
{
    std::string wire = "SEND\ndestination:/q/a\nx-a:1\nx-b:a\\cb\nx-c:3\r\nx-d:4\n\n"s;
    wire.push_back('\0');
    server_reader reader;
    std::vector<std::pair<std::string, bool>> seen;
    const auto on_frame = [&](const server_reader& r) {
        r.each_header([&](const header& h) { seen.emplace_back(std::string(h.key), h.wire); });
    };
    check(!reader.feed(wire.data(), wire.size(), on_frame), "кадр целиком");
    check(seen == std::vector<std::pair<std::string, bool>>{{"destination", true}, {"x-a", true}, {"x-b", false}, {"x-c", true}, {"x-d", true}},
        "wire у целых строк, нет у раскодированной");
    // Разрыв посреди x-a: этот заголовок уходит в арену и теряет wire, остальные из второго куска — нет.
    seen.clear();
    server_reader split;
    const auto cut = wire.find("x-a:1") + 2;
    std::string a = wire.substr(0, cut), b = wire.substr(cut);
    check(!split.feed(a.data(), a.size(), on_frame) && !split.feed(b.data(), b.size(), on_frame), "кадр в два куска");
    check(seen.size() == 5 && !seen[0].second && !seen[1].second && !seen[2].second && seen[3].second && seen[4].second,
        "wire только у строк второго куска");
}

// Склейка даёт те же байты, что запись по одному и что брокер в on_send, при любом разрыве потока.
static void test_app_headers_every_split()
{
    const std::vector<std::string> frames = {
        "SEND\ndestination:/q/a\nx-a:1\nx-b:a\\cb\nreceipt:r1\nx-c:3\r\nx-d:4\nid:7\nx-e:\nx-a:dup\ntransaction:t\nx-f:\\\\n\\n\ncontent-length:3\n\nabc"s,
        "SEND\r\ndestination:/q/b\r\nx-a:1\r\nx-b:2\r\ncontent-length:0\r\n\r\n"s,
        "SEND\nx-a:1\nx-b:2\nx-c:3\ndestination:/q/c\nx-d:4\nx-e:5\n\n"s,
        "SEND\ndestination:/q/d\n\n"s,
    };
    const auto keep_all = [](std::string_view) { return false; };
    for (auto frame : frames)
    {
        frame.push_back('\0');
        for (std::size_t step = 1; step <= frame.size(); ++step)
        {
            server_reader reader;
            int frames_seen = 0;
            const auto on_frame = [&](const server_reader& r) {
                ++frames_seen;
                check(app_headers(r, broker_skips) == headers_one_by_one(r, broker_skips), "склейка = по одному (служебные брокера)");
                check(app_headers(r, broker_skips) == broker_on_send_headers(r), "склейка = on_send брокера");
                check(app_headers(r, keep_all) == headers_one_by_one(r, keep_all), "склейка = по одному (все)");
            };
            std::string piece;
            for (std::size_t at = 0; at < frame.size(); at += step)
            {
                piece.assign(frame.substr(at, step));
                check(!reader.feed(piece.data(), piece.size(), on_frame), "разбор куска");
                piece.assign(piece.size(), '\xee');
            }
            check(frames_seen == 1, "кадр получен");
        }
    }
}

// Эталон: копия send(destination, headers, body) из stompclient connection.hpp (с исправленным резервом).
static std::string client_send_reference(std::string_view destination, std::initializer_list<field> headers, std::string_view body,
    std::string_view id)
{
    std::string out(detail::head_bound("SEND", headers) + 64 + 2 * destination.size() + id.size() + body.size() + 1, '\0');
    auto* p = put(out.data(), "SEND\ndestination:");
    p = put_escaped(p, destination);
    p = put(p, "\nreceipt:");
    p = put(p, id);
    *p++ = '\n';
    for (const auto& h : headers)
    {
        p = put(p, h.key);
        *p++ = ':';
        p = put(p, h.val);
        *p++ = '\n';
    }
    p = detail::put_content_length(p, body.size());
    *p++ = '\n';
    p = put(p, body);
    *p++ = '\0';
    out.resize(static_cast<std::size_t>(p - out.data()));
    return out;
}

// initializer_list живёт только до конца выражения: каждый случай — отдельный вызов.
static void check_send_wire(std::string_view destination, std::initializer_list<field> headers, std::string_view body)
{
    test_out out;
    write_send_wire(out, destination, headers, body, "1f");
    check(out.data == client_send_reference(destination, headers, body, "1f"), "write_send_wire = send(headers) клиента");
    const auto f = read_all<server_reader>(out.data, out.data.size());
    check(f.size() == 1 && f[0].cmd == server_command::send && f[0].body == body, "кадр SEND читается");
    check(value_of(f[0].headers, "destination") == destination && value_of(f[0].headers, "content-length") == std::to_string(body.size()),
        "адрес раскодирован, длина всегда");
}

static void test_write_send_wire()
{
    check_send_wire("/queue/a", {{"x-a", "1"}, {"x-empty", ""}, {"x-wire", "a\\cb"}}, "abc");
    check_send_wire("/queue/b:c", {}, "");
    check_send_wire(std::string(4000, ':'), {{"x-a", "1"}}, std::string_view("a\0b", 3));
    test_out out;
    write_send_wire(out, "/q", {{"x-empty", ""}}, "");
    const auto f = read_all<server_reader>(out.data, out.data.size());
    check(value_of(f[0].headers, "x-empty").empty() && value_of(f[0].headers, "receipt") == "<нет>"
            && value_of(f[0].headers, "content-length") == "0",
        "пустое значение сохранено, без квитанции, content-length:0");
}

// Шапка большого кадра в string_out та же, что write_forward_head_to.
static void test_string_out()
{
    std::string wire = "MESSAGE\nsubscription:s\ndestination:/queue/a\nmessage-id:7\nx-app:a\\cb\nx-b:2\ncontent-length:3\n\nabc"s;
    wire.push_back('\0');
    client_reader reader;
    const auto skip = [](std::string_view key) { return key == "subscription" || key == "destination" || key == "message-id"; };
    check(!reader.feed(wire.data(), wire.size(), [&](const client_reader& r) {
        string_out head;
        write_forward_head(head, "SEND", {{"destination", "/queue/b"}, {"receipt", "9"}}, r, skip, 70000);
        std::string ref(forward_head_size_bound("SEND", {{"destination", "/queue/b"}, {"receipt", "9"}}, r, skip), '\0');
        ref.resize(write_forward_head_to(ref.data(), "SEND", {{"destination", "/queue/b"}, {"receipt", "9"}}, r, skip, 70000));
        check(head.data == ref, "string_out = write_forward_head_to");
        head.clear();
        check(head.data.empty(), "clear");
    }), "кадр для шапки");
}

// Экранирование кусками даёт те же байты, что посимвольное.
static void test_put_escaped_spans()
{
    const auto per_char = [](std::string_view text) {
        std::string rc;
        for (char c : text)
        {
            switch (c)
            {
            case '\\': rc += "\\\\"; break;
            case '\n': rc += "\\n"; break;
            case '\r': rc += "\\r"; break;
            case ':': rc += "\\c"; break;
            default: rc += c;
            }
        }
        return rc;
    };
    std::uint32_t seed = 12345;
    const char alphabet[] = {'a', 'b', ':', '\\', '\n', '\r', '\0', 'z'};
    for (int n = 0; n != 2000; ++n)
    {
        std::string text;
        seed = seed * 1103515245 + 12345;
        const auto len = (seed >> 16) % 40;
        for (std::uint32_t i = 0; i != len; ++i)
        {
            seed = seed * 1103515245 + 12345;
            text.push_back(alphabet[(seed >> 16) % sizeof alphabet]);
        }
        std::string out(text.size() * 2, '\0');
        out.resize(static_cast<std::size_t>(put_escaped(out.data(), text) - out.data()));
        check(out == per_char(text), "экранирование кусками = посимвольное");
    }
    // Быстрая проверка идёт словами по 8 байт с перекрытием последнего: спецсимвол на каждом месте при каждой длине,
    // и байты-соседи спецсимволов (на единицу больше или меньше, со старшим битом), которые экранировать нельзя.
    const auto escaped = [](std::string_view text) {
        std::string out(text.size() * 2, '\0');
        out.resize(static_cast<std::size_t>(put_escaped(out.data(), text) - out.data()));
        return out;
    };
    const unsigned char neighbours[] = {0x09, 0x0b, 0x0c, 0x0e, 0x39, 0x3b, 0x5b, 0x5d, 0x8a, 0x8d, 0xba, 0xdc, 0x00, 0x80, 0xff, 0x01};
    for (std::size_t len = 0; len != 34; ++len)
    {
        std::string plain(len, 'a');
        for (std::size_t i = 0; i != len; ++i)
            plain[i] = static_cast<char>(neighbours[(i * 7 + len) % sizeof neighbours]);
        check(escaped(plain) == plain && !detail::needs_escape(plain), "соседи спецсимволов не экранируются");
        for (std::size_t at = 0; at != len; ++at)
            for (const char special : {'\\', '\n', '\r', ':'})
            {
                auto text = plain;
                text[at] = special;
                check(detail::needs_escape(text) && escaped(text) == per_char(text), "спецсимвол найден на любом месте");
            }
    }
}

// ---- правки по ревью шагов 1–2 ----

// Тело начали снимать мимо разбора: пока оно не снято целиком, feed отказывает и ничего не трогает. Иначе кадр пришёл бы
// с телом из двух частей: начало в трубе, хвост в памяти.
static void test_external_body_whole()
{
    const auto none = [](const client_reader&) {};
    for (const std::size_t prefix : {std::size_t{0}, std::size_t{2}})
    {
        client_reader reader({.pipe_body = 1});
        const std::string head = "MESSAGE\nmessage-id:1\ncontent-length:5\n\n" + std::string("ab", prefix);
        check(!reader.feed(head.data(), head.size(), none), "шапка и начало");
        check(reader.big_body_left() == 5 - prefix && reader.body().size() == prefix, "начало в разборе");
        reader.drop_body_prefix();
        const std::string rest = "cde"s + std::string(1, '\0');
        if (prefix)
            check(reader.consume_external(1), "один байт мимо разбора");
        const auto* refused = reader.feed(rest.data() + 1, rest.size() - 1, none);
        check(refused && refused == "external body not taken"sv, "feed посреди внешнего тела отклонён");
        check(reader.frames_end() == nullptr, "отказ не оставляет конец прошлого кадра");
        check(reader.body_left() == (prefix ? 2u : 5u) && reader.body().empty(), "отказ ничего не изменил");
        check(reader.consume_external(reader.body_left()) && reader.body_left() == 0, "остаток снят");
        int frames = 0;
        check(!reader.feed(rest.data() + 3, 1, [&](const client_reader& r) {
            ++frames;
            check(r.external_body() == 5 && r.body().empty(), "всё тело внешнее");
            check(r.declared_length() && *r.declared_length() == 5, "длина доступна в обработчике");
        }) && frames == 1, "кадр после внешнего тела");
        check(!reader.declared_length(), "после кадра объявленной длины нет");
    }
    // Отказ из-за незабранного начала тоже не оставляет адрес конца прошлого кадра.
    client_reader reader({.pipe_body = 1, .borrow_prefix = true});
    std::string first = "RECEIPT\nreceipt-id:1\n\n"s;
    first.push_back('\0');
    first += "MESSAGE\nmessage-id:2\ncontent-length:5\n\nab"sv;
    check(!reader.feed(first.data(), first.size(), none) && reader.frames_end() != nullptr, "кадр и начало следующего");
    const char more = 'c';
    check(reader.feed(&more, 1, none) != nullptr && reader.frames_end() == nullptr, "начало не забрано: конца кадра нет");
}

// Пустое представление без адреса: тело, значения и строка под экранирование.
static void test_empty_views()
{
    char buffer[8];
    check(put(buffer, std::string_view{}) == buffer && put_escaped(buffer, std::string_view{}) == buffer, "пустой put");
    test_out out;
    write_send_wire(out, "/q", {{"x-a", std::string_view{}}}, std::string_view{});
    std::string want = "SEND\ndestination:/q\nx-a:\ncontent-length:0\n\n"s;
    want.push_back('\0');
    check(out.data == want, "SEND с пустыми представлениями");
    test_out frame;
    write_frame(frame, "SEND", {{"destination", "/q"}, {"receipt", std::string_view{}}}, std::string_view{});
    check(frame.data == "SEND\ndestination:/q\n\n"s + std::string(1, '\0'), "write_frame с пустыми представлениями");
}

// receipt экранируется, content-length пишет только сама функция.
static void test_send_wire_service_headers()
{
    test_out out;
    write_send_wire(out, "/q", {{"content-length", "999"}, {"x-a", "1"}}, "abc", "r:1\n");
    std::string want = "SEND\ndestination:/q\nreceipt:r\\c1\\n\nx-a:1\ncontent-length:3\n\nabc"s;
    want.push_back('\0');
    check(out.data == want, "байты SEND: receipt экранирован, чужая длина отброшена");
    const auto f = read_all<server_reader>(out.data, 1);
    check(f.size() == 1 && f[0].body == "abc" && value_of(f[0].headers, "receipt") == "r:1\n", "кадр читается, квитанция цела");
}

// Заранее заданные байты для обоих наборов служебных заголовков: брокера (SEND в очередь) и клиента (forward).
static void test_app_headers_expected_bytes()
{
    std::string wire = "SEND\ndestination:/q/a\nid:7\ntransaction:t\nx-e:\nx-e:second\nreceipt:r\nx-a:a\\cb\ncontent-length:1\n\nz"s;
    wire.push_back('\0');
    const auto client_skips = [](std::string_view key) {
        return key == "subscription" || key == "message-id" || key == "destination" || key == "ack" || key == "receipt";
    };
    for (std::size_t step : {std::size_t{1}, std::size_t{9}, wire.size()})
    {
        server_reader reader;
        int frames = 0;
        const auto on_frame = [&](const server_reader& r) {
            ++frames;
            check(app_headers(r, broker_skips) == "id:7\nx-e:\nx-e:second\nx-a:a\\cb\n", "набор брокера: transaction убран, id и дубликат целы");
            check(app_headers(r, client_skips) == "id:7\ntransaction:t\nx-e:\nx-e:second\nx-a:a\\cb\n", "набор клиента: transaction проходит");
        };
        std::string piece;
        for (std::size_t at = 0; at < wire.size(); at += step)
        {
            piece.assign(wire.substr(at, step));
            check(!reader.feed(piece.data(), piece.size(), on_frame), "разбор");
        }
        check(frames == 1, "кадр получен");
    }
}

// Читатель без поля wire у заголовка (прежний вид: key, val, decoded) пишется по одному.
struct old_header
{
    std::string_view key, val;
    bool decoded;
};

struct old_reader
{
    std::vector<old_header> headers;

    template<class F>
    void each_header(F&& fn) const
    {
        for (const auto& h : headers)
            fn(h);
    }

    std::size_t header_bound() const noexcept
    {
        std::size_t rc = 0;
        for (const auto& h : headers)
            rc += 2 * (h.key.size() + h.val.size()) + 2;
        return rc;
    }
};

static void test_app_headers_without_wire()
{
    const old_reader r{{{"x-a", "1", false}, {"content-length", "9", false}, {"x-b", "a:b", true}}};
    check(app_headers(r, [](std::string_view) { return false; }) == "x-a:1\nx-b:a\\cb\n", "читатель без wire");
}

// Несколько кадров подряд в одной строке и её повторное использование.
static void test_string_out_frames()
{
    string_out out;
    write_receipt(out, "1");
    write_receipt(out, "2");
    std::string want = "RECEIPT\nreceipt-id:1\n\n"s;
    want.push_back('\0');
    want += "RECEIPT\nreceipt-id:2\n\n"sv;
    want.push_back('\0');
    check(out.data == want, "два кадра подряд");
    out.clear();
    write_head(out, "SEND", {{"destination", "/q:1"}}, 70000);
    check(out.data == "SEND\ndestination:/q\\c1\ncontent-length:70000\n\n", "шапка после clear");
}

// Поля с именами, известными при сборке: те же байты, что у формы со списком, и ожидаемые байты для числовых
// значений и хвостов кадра.
template<class... Parts>
static std::string typed(std::string_view cmd, const Parts&... parts)
{
    test_out out;
    write_frame(out, cmd, parts...);
    return out.data;
}

static std::string listed(std::string_view cmd, std::initializer_list<field> headers, std::string_view body = {},
    escaping mode = escaping::on)
{
    test_out out;
    write_frame(out, cmd, headers, body, mode);
    return out.data;
}

static void test_typed_frame()
{
    const std::string nul(1, '\0');
    const std::vector<std::string> values = {"", "x", "/queue/a", "a:b", "line\nbreak\r\\", std::string(40, ':'), std::string(300, 'v'),
        std::string("\x8a\xba", 2)};
    for (const auto& a : values)
        for (const auto& b : values)
        {
            const std::string_view body = b;
            // текст: экранирование как у списка; пустое значение пропускается
            check(typed("SEND", hdr("destination", a), hdr("receipt", b), with_body(body))
                    == listed("SEND", {{"destination", a}, {"receipt", b}}, body), "текст: поля = список");
            check(typed("ACK", hdr("id", a), hdr("receipt", b)) == listed("ACK", {{"id", a}, {"receipt", b}}), "без тела = список");
            // проводной вид: как есть, как список без экранирования
            check(typed("CONNECT", hdr("host", as_wire(a)), hdr("login", as_wire(b)))
                    == listed("CONNECT", {{"host", a}, {"login", b}}, {}, escaping::off), "проводной вид = список без экранирования");
        }
    // готовые кадры клиента пишутся через поля: байты прежние
    for (const auto& a : values)
        for (const auto& b : values)
        {
            test_out out;
            write_connect(out, a, b, "p", "1,2");
            check(out.data == listed("CONNECT", {{"accept-version", "1.2"}, {"host", a}, {"login", b}, {"passcode", "p"}, {"heart-beat", "1,2"}},
                {}, escaping::off), "CONNECT");
            test_out sub;
            write_subscribe(sub, a, b, "client", a, b, "next");
            check(sub.data == listed("SUBSCRIBE", {{"destination", a}, {"id", b}, {"ack", "client"}, {"receipt", a}, {"prefetch-count", b},
                {"x-stream-offset", "next"}}), "SUBSCRIBE");
            test_out send;
            write_send(send, a, b, a);
            check(send.data == listed("SEND", {{"destination", a}, {"receipt", a}}, b), "SEND");
            test_out ack;
            write_ack(ack, a, b);
            write_nack(ack, a, b);
            write_unsubscribe(ack, a, b);
            write_disconnect(ack, b);
            check(ack.data == listed("ACK", {{"id", a}, {"receipt", b}}) + listed("NACK", {{"id", a}, {"receipt", b}})
                    + listed("UNSUBSCRIBE", {{"id", a}, {"receipt", b}}) + listed("DISCONNECT", {{"receipt", b}}), "ACK, NACK, UNSUBSCRIBE, DISCONNECT");
        }
    // числа и хвосты: ожидаемые байты
    check(typed("SEND", hdr("destination", "/q:1"), hdr("timestamp", std::uint64_t{1795610067172}), hdr("session", as_hex(0xdeadbeef)),
            hdr("n", 0), hdr("prefetch-count", 5000LL), with_body("ab"))
        == "SEND\ndestination:/q\\c1\ntimestamp:1795610067172\nsession:deadbeef\nn:0\nprefetch-count:5000\ncontent-length:2\n\nab" + nul,
        "числа пишутся на место");
    check(typed("SEND", hdr("destination", "/q"), with_body("")) == "SEND\ndestination:/q\n\n" + nul, "пустое тело: без content-length");
    check(typed("SEND", hdr("destination", "/q"), with_sized_body("")) == "SEND\ndestination:/q\ncontent-length:0\n\n" + nul,
        "with_sized_body: длина всегда");
    check(typed("MESSAGE", hdr("subscription", "s"), with_length(70000)) == "MESSAGE\nsubscription:s\ncontent-length:70000\n\n",
        "with_length: только шапка, без нуля");
    check(typed("DISCONNECT") == "DISCONNECT\n\n" + nul, "кадр без полей");
    check(typed("SEND", hdr("a", std::string_view{}), with_body(std::string_view{})) == "SEND\n\n" + nul, "пустые представления");
    check(typed("SEND", hdr("u64", ~0ull), hdr("hex", as_hex(~0ull))) == "SEND\nu64:18446744073709551615\nhex:ffffffffffffffff\n\n" + nul,
        "предельные числа укладываются в оценку");
    // кадр читается обратно
    const auto f = read_all<server_reader>(typed("SEND", hdr("destination", "/q:1"), hdr("x", as_wire("a\\cb")), with_body("z")), 1);
    check(f.size() == 1 && value_of(f[0].headers, "destination") == "/q:1" && value_of(f[0].headers, "x") == "a:b" && f[0].body == "z",
        "кадр из полей читается");
}

// header::is: сравнение имени с литералом.
static void test_header_is()
{
    std::string wire = "MESSAGE\nsubscription:s\nsub:x\nreply-to:/q\n\n"s;
    wire.push_back('\0');
    client_reader reader;
    std::vector<int> seen;
    check(!reader.feed(wire.data(), wire.size(), [&](const client_reader& r) {
        r.each_header([&](const header& h) {
            seen.push_back(h.is("subscription") ? 1 : h.is("sub") ? 2 : h.is("reply-to") ? 3 : h.is("reply-t") || h.is("reply-too") ? 9 : 0);
        });
    }), "кадр");
    check(seen == std::vector<int>{1, 2, 3}, "имена различаются по длине и содержимому");
}

// Имена известных заголовков: написание закреплено тестом; одно имя служит для записи и для чтения.
static_assert(!std::invocable<decltype(header::content_length), int>, "content-length пишет только сам write_frame");
static_assert(std::invocable<decltype(header::destination), std::string_view>);

static void test_named_headers()
{
    const std::vector<std::pair<std::string_view, std::string_view>> names = {
        {header::accept_version.text(), "accept-version"}, {header::ack.text(), "ack"}, {header::content_length.text(), "content-length"},
        {header::content_type.text(), "content-type"}, {header::destination.text(), "destination"}, {header::heart_beat.text(), "heart-beat"},
        {header::host.text(), "host"}, {header::id.text(), "id"}, {header::login.text(), "login"}, {header::message.text(), "message"},
        {header::message_id.text(), "message-id"}, {header::passcode.text(), "passcode"}, {header::receipt.text(), "receipt"},
        {header::receipt_id.text(), "receipt-id"}, {header::server.text(), "server"}, {header::session.text(), "session"},
        {header::subscription.text(), "subscription"}, {header::transaction.text(), "transaction"}, {header::version.text(), "version"},
        {header::amqp_message_id.text(), "amqp-message-id"}, {header::amqp_type.text(), "amqp_type"}, {header::app_id.text(), "app-id"},
        {header::cluster_id.text(), "cluster-id"}, {header::content_encoding.text(), "content-encoding"},
        {header::correlation_id.text(), "correlation-id"}, {header::delivery_mode.text(), "delivery-mode"},
        {header::expiration.text(), "expiration"}, {header::persistent.text(), "persistent"}, {header::priority.text(), "priority"},
        {header::redelivered.text(), "redelivered"}, {header::reply_to.text(), "reply-to"}, {header::timestamp.text(), "timestamp"},
        {header::user_id.text(), "user-id"}, {header::auto_delete.text(), "auto_delete"}, {header::durable.text(), "durable"},
        {header::expires.text(), "expires"}, {header::prefetch_count.text(), "prefetch-count"}, {header::requeue.text(), "requeue"},
        {header::dead_letter_exchange.text(), "x-dead-letter-exchange"}, {header::dead_letter_routing_key.text(), "x-dead-letter-routing-key"},
        {header::max_length.text(), "x-max-length"}, {header::max_length_bytes.text(), "x-max-length-bytes"},
        {header::max_priority.text(), "x-max-priority"}, {header::message_ttl.text(), "x-message-ttl"},
        {header::original_exchange.text(), "x-original-exchange"}, {header::original_routing_key.text(), "x-original-routing-key"},
        {header::queue_name.text(), "x-queue-name"}, {header::queue_type.text(), "x-queue-type"}, {header::stream_offset.text(), "x-stream-offset"},
    };
    for (const auto& [got, want] : names)
        check(got == want, "написание имени заголовка");

    const std::string nul(1, '\0');
    // запись: имя из списка = hdr с тем же литералом, для каждого вида значения
    check(typed("SEND", header::destination("/q:1"), header::reply_to(as_wire("/q\\c2")), header::timestamp(std::uint64_t{17}),
            header::session(as_hex(255)), with_body("b"))
        == typed("SEND", hdr("destination", "/q:1"), hdr("reply-to", as_wire("/q\\c2")), hdr("timestamp", std::uint64_t{17}),
            hdr("session", as_hex(255)), with_body("b")), "имя из списка = hdr");
    check(typed("SEND", header::destination("/q:1"), header::receipt("r"), with_body("b"))
        == "SEND\ndestination:/q\\c1\nreceipt:r\ncontent-length:1\n\nb" + nul, "байты кадра с именами");

    // команды с дополнительными полями: обязательные заголовки ставит команда
    test_out out;
    write_send(out, "/q", header::reply_to("/r"), header::receipt("1"), with_body("x"));
    write_subscribe(out, "/q", "s1", header::ack("client"), header::prefetch_count(100));
    write_unsubscribe(out, "s1", header::receipt("2"));
    write_ack(out, "m1", header::transaction("t"));
    write_nack(out, "m2", header::transaction("t"));
    write_begin(out, "t");
    write_commit(out, "t", header::receipt("3"));
    write_abort(out, "t");
    write_disconnect(out, header::receipt("4"));
    check(out.data == "SEND\ndestination:/q\nreply-to:/r\nreceipt:1\ncontent-length:1\n\nx" + nul
            + "SUBSCRIBE\ndestination:/q\nid:s1\nack:client\nprefetch-count:100\n\n" + nul
            + "UNSUBSCRIBE\nid:s1\nreceipt:2\n\n" + nul
            + "ACK\nid:m1\ntransaction:t\n\n" + nul
            + "NACK\nid:m2\ntransaction:t\n\n" + nul
            + "BEGIN\ntransaction:t\n\n" + nul
            + "COMMIT\ntransaction:t\nreceipt:3\n\n" + nul
            + "ABORT\ntransaction:t\n\n" + nul
            + "DISCONNECT\nreceipt:4\n\n" + nul, "команды с дополнительными полями");

    // чтение теми же именами: is и find
    std::string wire = "MESSAGE\nsubscription:s\nmessage-id:7\nreply-to:/r\ncontent-length:1\n\nz"s;
    wire.push_back('\0');
    client_reader reader;
    int frames = 0;
    check(!reader.feed(wire.data(), wire.size(), [&](const client_reader& r) {
        ++frames;
        std::string seen;
        r.each_header([&](const header& h) {
            seen += h.is(header::subscription) ? 's' : h.is(header::message_id) ? 'm' : h.is(header::reply_to) ? 'r'
                : h.is(header::content_length) ? 'l' : '?';
        });
        check(seen == "smrl", "is по именам из списка");
        bool found = false;
        check(r.find(header::reply_to, &found).val == "/r" && found, "find по имени из списка");
        check(r.find(header::receipt_id, &found).val.empty() && !found, "find: такого заголовка нет");
        check(r.find(header::message_id).val == r.find("message-id").val, "find по имени = find по строке");
    }) && frames == 1, "кадр для чтения по именам");
}

// ---- типовые операции сервера (server.hpp) ----

// Читатель-обёртка: считает обходы заголовков.
struct counting_reader
{
    const server_reader& r;
    mutable int passes{};

    template<class F>
    void each_header(F&& fn) const
    {
        ++passes;
        r.each_header(fn);
    }
    // header_bound() здесь нет нарочно: это ещё один обход, и с ним SEND не соберётся.
    server_command cmd() const noexcept { return r.cmd(); }
    std::string_view body() const noexcept { return r.body(); }
    std::uint64_t external_body() const noexcept { return r.external_body(); }
};

// Эталон записи SEND: заголовки как в on_send брокера до переноса, затем content-length, пустая строка, тело и ноль.
static std::string broker_record(const server_reader& f)
{
    auto rc = broker_on_send_headers(f);
    const auto external = f.external_body();
    rc += "content-length:" + std::to_string(external ? external : f.body().size()) + "\n\n";
    if (!external)
    {
        rc += f.body();
        rc.push_back('\0');
    }
    return rc;
}

static void test_send_message()
{
    const std::string nul(1, '\0');
    struct expect
    {
        std::string frame, destination_wire, receipt;
        bool receipt_present;
        // Заранее заданные байты записи: не зависят ни от кода записи, ни от копии кода брокера.
        std::string record;
    };
    const std::vector<expect> cases = {
        {"SEND\ndestination:/q/a\nx-a:1\nx-b:a\\cb\nreceipt:r1\nx-c:3\r\nid:7\nx-e:\nx-a:dup\ntransaction:t\nreceipt:r2\ncontent-length:3\n\nabc",
            "/q/a", "r1", true, "x-a:1\nx-b:a\\cb\nx-c:3\nid:7\nx-e:\nx-a:dup\ncontent-length:3\n\nabc" + nul},
        // Первый destination пуст: действует первый непустой. Первый receipt пуст: он и действует, квитанции не будет.
        {"SEND\ndestination:\nreceipt:\ndestination:/q/b\nreceipt:late\nx-a:1\n\nbody", "/q/b", "", true, "x-a:1\ncontent-length:4\n\nbody" + nul},
        // Пустое тело.
        {"SEND\r\nx-a:1\r\ndestination:/q\\cc\r\ncontent-length:0\r\n\r\n", "/q\\cc", "", false, "x-a:1\ncontent-length:0\n\n" + nul},
        {"SEND\nx-a:1\n\n", "", "", false, "x-a:1\ncontent-length:0\n\n" + nul},
        // Бинарное тело с нулями.
        {"SEND\ndestination:/q/bin\ncontent-length:5\n\n" + std::string("a\0b\0c", 5), "/q/bin", "", false,
            "content-length:5\n\n" + std::string("a\0b\0c", 5) + nul},
        // Находка ревью этапа A. При разрыве перед blue ключ color и значение blue лежат в арене через один байт, и этот
        // байт — раскодированное значение соседнего поля. Прежний код брокера судил о двоеточии по расстоянию между
        // адресами и писал color\blue.
        {"SEND\ndestination:q\ncolor:blue\npath-separator:\\\\\n\n", "q", "", false, "color:blue\npath-separator:\\\\\ncontent-length:0\n\n" + nul},
    };
    const auto prefix = message_prefix("s", "d");
    for (const auto& c : cases)
    {
        const auto wire = c.frame + nul;
        // Все разрывы входа на один, два и три куска.
        for (std::size_t first = 0; first <= wire.size(); ++first)
        {
            for (std::size_t second = first; second <= wire.size(); ++second)
            {
                server_reader reader;
                int frames = 0;
                const bool whole = first == 0 && second == wire.size();
                const auto on_frame = [&](const server_reader& f) {
                    ++frames;
                    const counting_reader counted{f};
                    const auto m = prepare_send(counted);
                    check(counted.passes == 1, "подготовка SEND: один обход");
                    std::string scratch;
                    check(m.destination().wire(scratch) == c.destination_wire && m.destination().empty() == c.destination_wire.empty(), "адрес SEND");
                    check(m.receipt().present == c.receipt_present && m.receipt().text == c.receipt, "квитанция SEND");
                    std::string record(m.record_bound(), '\xee');
                    const auto size = m.put_record(record.data());
                    check(counted.passes == 2, "запись SEND: второй обход, других нет");
                    check(size <= record.size(), "запись в пределах оценки");
                    record.resize(size);
                    check(record == c.record, "байты записи SEND заданы заранее");
                    std::string message(message_bound(prefix, record.size()), '\xee');
                    message.resize(static_cast<std::size_t>(put_message(message.data(), prefix, 0x2a, record) - message.data()));
                    check(message == "MESSAGE\nsubscription:s\ndestination:d\nmessage-id:2a\n" + c.record, "байты MESSAGE заданы заранее");
                    // Кадр целиком в одном чтении: запись совпадает и с прежним кодом брокера.
                    if (whole)
                        check(record == broker_record(f), "запись SEND = запись брокера до переноса");
                };
                std::size_t at = 0;
                for (const auto end : {first, second, wire.size()})
                {
                    if (end == at)
                        continue;
                    std::string piece(wire.substr(at, end - at));
                    check(!reader.feed(piece.data(), piece.size(), on_frame), "разбор SEND");
                    // Вход больше не действителен: ссылки на него не должны остаться.
                    piece.assign(piece.size(), '\xee');
                    at = end;
                }
                check(frames == 1, "кадр SEND получен");
            }
        }
    }
    // Ожидаемые байты записи: тело в памяти.
    {
        std::string wire = "SEND\ndestination:/q\nreceipt:r\nid:7\nack:x\nx-a:a\\cb\nmessage-id:9\ncontent-length:2\n\nhi" + nul;
        server_reader reader;
        check(!reader.feed(wire.data(), wire.size(), [&](const server_reader& f) {
            const auto m = prepare_send(f);
            std::string record(m.record_bound(), '\0');
            record.resize(m.put_record(record.data()));
            check(record == "id:7\nx-a:a\\cb\ncontent-length:2\n\nhi" + nul, "байты записи: тело в памяти");
            check(m.body_size() == 2 && m.external_body() == 0, "размер тела в памяти");
        }), "кадр с телом в памяти");
    }
    // Тело в трубе: запись кончается пустой строкой, тело и ноль передаёт приложение.
    {
        server_reader reader({.pipe_body = 1000});
        const std::string head = "SEND\ndestination:/q\nx-a:1\ncontent-length:70000\n\nabc";
        int frames = 0;
        const auto on_frame = [&](const server_reader& f) {
            ++frames;
            const auto m = prepare_send(f);
            std::string record(m.record_bound(), '\0');
            record.resize(m.put_record(record.data()));
            check(record == "x-a:1\ncontent-length:70000\n\n", "байты записи: тело в трубе");
            check(m.external_body() == 70000 && m.body_size() == 70000 && m.body().empty(), "размер тела в трубе");
            check(record == broker_record(f), "запись с телом в трубе = запись брокера");
        };
        check(!reader.feed(head.data(), head.size(), on_frame) && !frames, "начало большого кадра");
        reader.drop_body_prefix();
        check(reader.consume_external(reader.body_left()), "тело снято");
        check(!reader.feed(nul.data(), 1, on_frame) && frames == 1, "кадр с телом в трубе");
    }
}

// Обычный путь SEND на прогретом читателе не выделяет память: ни разбор, ни подготовка, ни запись.
static void test_send_no_allocations()
{
    const std::string nul(1, '\0');
    const std::string destination = "/queue/" + std::string(300, 'd');
    const std::string receipt(300, 'r');
    const std::string frame = "SEND\ndestination:" + destination + "\nreply-to:/temp-queue/a\ntimestamp:1700000000000\namqp-message-id:"
        + std::string(64, 'm') + "\nreceipt:" + receipt + "\ncontent-length:256\n\n" + std::string(256, 'b') + nul;
    server_reader reader;
    std::string record(4096, '\0');
    std::string scratch;
    int frames = 0;
    std::size_t in_handler = 1;
    const auto on_frame = [&](const server_reader& f) {
        ++frames;
        const auto before = g_allocations;
        const auto m = prepare_send(f);
        const auto to = m.destination().wire(scratch);
        const auto rc = m.receipt().wire(scratch);
        const auto bound = m.record_bound();
        const auto size = bound <= record.size() ? m.put_record(record.data()) : 0;
        in_handler = g_allocations - before;
        check(to == destination && rc == receipt && size > 256 && scratch.empty(), "длинные адрес и квитанция без копии");
    };
    // Первый кадр прогревает читатель, второй меряется.
    check(!reader.feed(frame.data(), frame.size(), on_frame), "SEND, прогрев");
    const auto before = g_allocations;
    check(!reader.feed(frame.data(), frame.size(), on_frame), "SEND");
    check(frames == 2 && in_handler == 0, "подготовка и запись SEND не выделяют память");
    check(g_allocations == before, "разбор кадра на прогретом читателе не выделяет память");
}

// Прогретый читатель не выделяет память и тогда, когда кадр разорван между чтениями и значения экранированы: вектор
// полей и арена дорастают до наибольшего кадра и дальше переиспользуются. Кадр больше всех прежних может вырастить
// память один раз, дальше снова ни одного выделения.
static std::string frame_with_headers(int headers)
{
    std::string frame = "SEND\ndestination:/queue/a\\cb\nreceipt:r-" + std::string(40, '7');
    for (int i = 0; i != headers; ++i)
        frame += "\nx-h" + std::to_string(i) + ":v\\\\" + std::string(30, static_cast<char>('a' + i % 26));
    return frame + "\ncontent-length:300\n\n" + std::string(300, 'b') + std::string(1, '\0');
}

static void test_reader_steady_no_allocations()
{
    std::string stream;
    for (int i = 0; i != 64; ++i)
        stream += frame_with_headers(12);
    server_reader reader;
    std::size_t frames = 0;
    std::size_t decoded = 0;
    const auto on_frame = [&](const server_reader& f) {
        ++frames;
        f.each_header([&](const header& h) { decoded += h.decoded; });
    };
    const auto feed_in = [&](const std::string& data, std::size_t step) {
        for (std::size_t off = 0; off < data.size(); off += step)
            check(!reader.feed(data.data() + off, std::min(step, data.size() - off), on_frame), "разбор кусками");
    };
    const std::size_t steps[] = {7, 64, 1000, stream.size()};
    // Прогрев: тот же поток кусками всех размеров, что будут дальше.
    for (const auto step : steps)
        feed_in(stream, step);
    const auto before = g_allocations;
    for (int rep = 0; rep != 10; ++rep)
        for (const auto step : steps)
            feed_in(stream, step);
    check(g_allocations == before, "прогретый читатель: ни одного выделения при разрывах и экранировании");
    check(frames == 64 * 4 * 11 && decoded >= frames * 13, "все кадры разобраны, экранированные значения раскодированы");

    std::string bigger;
    for (int i = 0; i != 8; ++i)
        bigger += frame_with_headers(48);
    feed_in(bigger, 7);
    const auto grown = g_allocations;
    for (int rep = 0; rep != 5; ++rep)
        feed_in(bigger, 7);
    feed_in(stream, 7);
    check(g_allocations == grown, "после кадра больше прежних память больше не растёт");
}

// Находки ревью этапа A.
static void test_stage_a_review()
{
    const std::string nul(1, '\0');
    const auto ignore = [](const server_reader&) {};
    // Объявленная длина сверх предела: отказ в том же feed, где прочитана строка content-length. Пустую строку не ждём.
    {
        const std::string head = "SEND\ndestination:q\ncontent-length:9\n";
        server_reader over({.max_body = 8});
        const auto* error = over.feed(head.data(), head.size(), ignore);
        check(error && error == "body too large"sv, "объявленная длина сверх предела: отказ до конца шапки");
        server_reader exact({.max_body = 9});
        check(!exact.feed(head.data(), head.size(), ignore), "объявленная длина на пределе проходит");
        server_reader bytes({.max_body = 8});
        error = nullptr;
        std::size_t at = 0;
        for (; at != head.size() && !error; ++at)
            error = bytes.feed(&head[at], 1, ignore);
        check(error && error == "body too large"sv && at == head.size(), "по байту: отказ на конце строки content-length");
        check(bytes.feed("\n", 1, ignore) != nullptr, "отказ необратим");
    }
    // CONNECT и CONNECTED идут без экранирования: значения буквальные и при любом разрыве не помечаются раскодированными.
    {
        const std::string head = "accept-version:1.2\nlogin:a:b\npasscode:p\\ss\\c\nreceipt:r:1\n";
        const std::string frame = "CONNECT\n" + head + "\n" + nul;
        for (std::size_t step = 1; step <= frame.size(); ++step)
        {
            server_reader reader;
            int frames = 0;
            const auto on_frame = [&](const server_reader& f) {
                ++frames;
                f.each_header([](const header& h) { check(!h.decoded, "значение CONNECT не раскодировано"); });
                check(f.find(header::login).val == "a:b" && f.find(header::passcode).val == "p\\ss\\c", "значения CONNECT буквальные");
                check(find_receipt(f).wire() == "r:1", "receipt у CONNECT в проводном виде без экранирования");
                // Запись очереди идёт в кадр с экранированием: буквальные значения CONNECT экранируются.
                std::string out(2 * head.size(), '\xee');
                out.resize(static_cast<std::size_t>(put_app_headers(out.data(), f, [](std::string_view) { return false; }) - out.data()));
                check(out == "accept-version:1.2\nlogin:a\\cb\npasscode:p\\\\ss\\\\c\nreceipt:r\\c1\n", "значения CONNECT в записи с экранированием");
                // В кадр без экранирования они пересылаются как пришли.
                string_out raw;
                write_forward(raw, "CONNECT", {}, f, [](std::string_view) { return false; }, {});
                check(raw.data == "CONNECT\n" + head + "content-length:0\n\n" + nul, "заголовки CONNECT пересылаются как пришли");
            };
            std::string piece;
            for (std::size_t at = 0; at < frame.size(); at += step)
            {
                piece.assign(frame.substr(at, step));
                check(!reader.feed(piece.data(), piece.size(), on_frame), "разбор CONNECT");
                piece.assign(piece.size(), '\xee');
            }
            check(frames == 1, "кадр CONNECT получен");
        }
        const std::string connected = "CONNECTED\nversion:1.2\nserver:x:y\\n\n\n" + nul;
        for (std::size_t step = 1; step <= connected.size(); ++step)
        {
            client_reader reader;
            int frames = 0;
            std::string piece;
            for (std::size_t at = 0; at < connected.size(); at += step)
            {
                piece.assign(connected.substr(at, step));
                check(!reader.feed(piece.data(), piece.size(), [&](const client_reader& f) {
                    ++frames;
                    f.each_header([](const header& h) { check(!h.decoded, "значение CONNECTED не раскодировано"); });
                    check(f.find(header::server).val == "x:y\\n", "значение CONNECTED буквальное");
                }), "разбор CONNECTED");
            }
            check(frames == 1, "кадр CONNECTED получен");
        }
        // У команды STOMP экранирование обычное.
        const std::string stomp = "STOMP\nlogin:a\\cb\n\n" + nul;
        server_reader reader;
        check(!reader.feed(stomp.data(), stomp.size(), [](const server_reader& f) {
            f.each_header([](const header& h) { check(h.decoded && h.val == "a:b" && wire_text(h.val, h.decoded) == "a\\cb", "значение STOMP раскодировано"); });
        }), "разбор STOMP");
    }
    // Тело без content-length мимо разбора не снимают: drop_body_prefix ничего не делает, предел не обойти.
    {
        server_reader reader({.max_unsized_body = 10});
        const std::string start = "SEND\ndestination:q\n\n12345678";
        check(!reader.feed(start.data(), start.size(), ignore), "начало тела без длины");
        reader.drop_body_prefix();
        check(reader.external_body() == 0, "тело без длины внешним не становится");
        const auto* error = reader.feed("abc", 3, ignore);
        check(error && error == "body too large"sv, "предел тела без длины после drop_body_prefix");
    }
    // Наличие заголовка и пустое значение в результатах разбора различаются.
    {
        const std::string wire = "SUBSCRIBE\ndestination:/q\nid:\n\n" + nul + "UNSUBSCRIBE\nreceipt:\n\n" + nul + "SEND\ndestination:/q\n\n" + nul;
        server_reader reader;
        int frames = 0;
        check(!reader.feed(wire.data(), wire.size(), [&](const server_reader& f) {
            ++frames;
            if (f.cmd() == server_command::subscribe)
            {
                subscribe_request r;
                check(parse_subscribe(f, r) == refusal::subscribe_id_empty, "пустой id");
                check(r.has_destination && r.has_id && !r.has_receipt && r.id.empty(), "SUBSCRIBE: наличие полей");
            }
            else if (f.cmd() == server_command::unsubscribe)
            {
                unsubscribe_request r;
                parse_unsubscribe(f, r);
                check(!r.has_id && r.has_receipt && r.receipt.empty(), "UNSUBSCRIBE: наличие полей");
            }
            else
            {
                // Значения переживают временный prepare_send: они ссылаются на кадр.
                const auto to = prepare_send(f).destination();
                const auto rc = prepare_send(f).receipt();
                check(to.text == "/q" && to.present && !rc.present, "значения SEND от временного объекта");
            }
        }) && frames == 3, "разбор трёх кадров");
    }
}

// ---- сессия сервера (server_session.hpp) ----

// Обработчик-протокол: записывает, какие хуки вызваны и с чем.
struct session_log
{
    std::vector<std::string> events{};
    std::optional<refusal> connect_reason{};
    std::optional<refusal> subscribe_reason{};
    std::optional<refusal> unsubscribe_reason{};
    // Хук закрывает соединение своей причиной.
    server_session* stop_in_connect{};
    server_session* stop_in_subscribe{};

    std::optional<refusal> on_connect(const server_reader&)
    {
        events.push_back("connect");
        if (stop_in_connect)
            stop_in_connect->stop();
        return connect_reason;
    }
    void on_send(const send_message<server_reader>& m)
    {
        std::string record(m.record_bound(), '\0');
        record.resize(m.put_record(record.data()));
        events.push_back("send " + m.destination().wire() + " receipt[" + m.receipt().wire() + "] " + std::to_string(record.size()));
    }
    std::optional<refusal> on_subscribe(const server_reader&, const subscribe_request& r)
    {
        events.push_back("subscribe " + r.destination + " " + r.id);
        if (stop_in_subscribe)
            stop_in_subscribe->stop();
        return subscribe_reason;
    }
    std::optional<refusal> on_unsubscribe(const server_reader&, const unsubscribe_request& r)
    {
        events.push_back("unsubscribe " + r.id);
        return unsubscribe_reason;
    }
    void on_disconnect(const server_reader&, const service_value& receipt)
    {
        events.push_back("disconnect [" + receipt.wire() + "]");
    }
    void on_refuse(refusal reason, std::string_view receipt)
    {
        events.push_back("refuse " + std::string(text(reason)) + " [" + std::string(receipt) + "]");
    }
};

// То же с хуком остальных команд.
struct session_log_other : session_log
{
    std::optional<refusal> other_reason{};

    std::optional<refusal> on_other(const server_reader& f)
    {
        events.push_back(f.method() == st_method_ack ? "other ack" : "other");
        return other_reason;
    }
};

template<class Log>
static void run_session(server_session& session, Log& log, std::string_view wire, std::size_t step)
{
    server_reader reader;
    std::string piece;
    for (std::size_t at = 0; at < wire.size(); at += step)
    {
        piece.assign(wire.substr(at, step));
        check(!reader.feed(piece.data(), piece.size(), [&](const server_reader& f) { session.on_frame(f, log); }), "разбор кадров сессии");
        piece.assign(piece.size(), '\xee');
    }
}

// Хуки холодных команд: что вернул хук и вызывал ли он stop(). Считает отказы и смотрит stopped() внутри них.
struct hook_matrix
{
    server_session& session;
    server_command target;
    bool stop_first;
    bool give_reason;
    int refused{};
    int disconnects{};
    bool stopped_inside{true};
    std::string receipt{};

    std::optional<refusal> act(server_command cmd)
    {
        if (cmd != target)
            return std::nullopt;
        if (stop_first)
            session.stop();
        return give_reason ? std::optional<refusal>(refusal::not_implemented) : std::nullopt;
    }
    std::optional<refusal> on_connect(const server_reader&) { return act(server_command::connect); }
    void on_send(const send_message<server_reader>&) {}
    std::optional<refusal> on_subscribe(const server_reader&, const subscribe_request&) { return act(server_command::subscribe); }
    std::optional<refusal> on_unsubscribe(const server_reader&, const unsubscribe_request&) { return act(server_command::unsubscribe); }
    std::optional<refusal> on_other(const server_reader&) { return act(server_command::other); }
    void on_disconnect(const server_reader&, const service_value&)
    {
        ++disconnects;
        stopped_inside = stopped_inside && session.stopped();
    }
    void on_refuse(refusal, std::string_view receipt_wire)
    {
        ++refused;
        stopped_inside = stopped_inside && session.stopped();
        receipt = receipt_wire;
    }
};

// Обработчик-шаблон: годится и для читателя-обёртки со счётчиком обходов.
struct counting_hooks
{
    std::string record = std::string(1024, '\0');
    std::size_t size{};
    template<class R> std::optional<refusal> on_connect(const R&) { return std::nullopt; }
    template<class M> void on_send(const M& m)
    {
        if (m.record_bound() <= record.size())
            size = m.put_record(record.data());
    }
    template<class R> std::optional<refusal> on_subscribe(const R&, const subscribe_request&) { return std::nullopt; }
    template<class R> std::optional<refusal> on_unsubscribe(const R&, const unsubscribe_request&) { return std::nullopt; }
    template<class R> void on_disconnect(const R&, const service_value&) {}
    void on_refuse(refusal, std::string_view) { check(false, "отказа быть не должно"); }
};

static void test_server_session_contract()
{
    const std::string nul(1, '\0');
    const std::string connect = "CONNECT\naccept-version:1.2\n\n" + nul;
    // Причина от хука — всегда ровно один on_refuse, даже если хук успел вызвать stop(). Без причины отказа нет.
    struct target
    {
        server_command cmd;
        std::string frame;
        const char* receipt;
    };
    const std::vector<target> targets = {
        {server_command::connect, "", ""},
        {server_command::subscribe, "SUBSCRIBE\ndestination:/q\nid:1\nreceipt:r\\c1\n\n" + nul, "r\\c1"},
        {server_command::unsubscribe, "UNSUBSCRIBE\nid:1\nreceipt:r2\n\n" + nul, "r2"},
        {server_command::other, "ACK\nid:1\nreceipt:r3\n\n" + nul, ""},
    };
    for (const auto& tg : targets)
    {
        for (const bool stop_first : {false, true})
        {
            for (const bool give_reason : {false, true})
            {
                server_session session;
                hook_matrix hooks{session, tg.cmd, stop_first, give_reason};
                // После целевой команды идёт ещё одна: после отказа или stop() она до хуков не доходит.
                const std::string wire = connect + tg.frame + "DISCONNECT\n\n" + nul;
                server_reader reader;
                check(!reader.feed(wire.data(), wire.size(), [&](const server_reader& f) { session.on_frame(f, hooks); }), "разбор");
                check(hooks.refused == (give_reason ? 1 : 0), "причина от хука даёт ровно один on_refuse, и после stop() тоже");
                check(hooks.stopped_inside, "внутри on_refuse и on_disconnect допуск уже закрыт");
                check(!give_reason || hooks.receipt == tg.receipt, "receipt отказа хука");
                const bool closed_by_hook = stop_first || give_reason;
                check(hooks.disconnects == (closed_by_hook ? 0 : 1) && session.stopped(), "после отказа или stop() команды не идут");
                if (tg.cmd == server_command::connect)
                    check(session.connected() == !closed_by_hook, "вход засчитан, только если хук его не закрыл");
            }
        }
    }
    // Повторный вход в любом сочетании CONNECT и STOMP.
    for (const auto* pair : {"CONNECT|STOMP", "STOMP|CONNECT", "STOMP|STOMP"})
    {
        const std::string_view names(pair);
        const auto bar = names.find('|');
        server_session session;
        session_log log;
        run_session(session, log, std::string(names.substr(0, bar)) + "\n\n" + nul + std::string(names.substr(bar + 1)) + "\n\n" + nul, 1);
        check(log.events == std::vector<std::string>{"connect", "refuse already connected []"}, "повторный вход");
    }
    // Всё, чего нет в server_command, после входа идёт в on_other с исходной командой; без хука отклоняется.
    {
        const std::vector<std::pair<const char*, stomptalk_method>> others = {{"ACK", st_method_ack}, {"NACK", st_method_nack},
            {"BEGIN", st_method_begin}, {"COMMIT", st_method_commit}, {"ABORT", st_method_abort}, {"MESSAGE", st_method_message},
            {"RECEIPT", st_method_receipt}, {"FOO", st_method_unknown}};
        for (const auto& [name, method] : others)
        {
            struct seen : session_log
            {
                stomptalk_method method{st_method_send};
                std::optional<refusal> on_other(const server_reader& f)
                {
                    method = f.method();
                    events.push_back("other");
                    return std::nullopt;
                }
            };
            const std::string wire = connect + name + "\nid:1\n\n" + nul;
            server_session session;
            seen with_hook;
            run_session(session, with_hook, wire, 1);
            check(with_hook.events == std::vector<std::string>{"connect", "other"} && with_hook.method == method && !session.stopped(),
                "команда вне server_command доходит до on_other");
            server_session plain;
            session_log without_hook;
            run_session(plain, without_hook, wire, 1);
            check(without_hook.events == std::vector<std::string>{"connect", "refuse method not implemented []"}, "без on_other команда отклоняется");
        }
    }
    // Шапки через настоящий feed: после stop() из обработчика шапки ни шапок, ни кадров приложение не получает.
    {
        const std::string wire = connect + "SEND\ndestination:/a\n\n1" + nul + "SEND\ndestination:/b\n\n2" + nul + "SEND\ndestination:/c\n\n3" + nul;
        for (const std::size_t step : {std::size_t{1}, wire.size()})
        {
            server_session session;
            session_log log;
            server_reader reader;
            int heads = 0;
            const auto on_frame = [&](const server_reader& f) { session.on_frame(f, log); };
            const auto on_head = [&](const server_reader& r) {
                session.on_head(r, [&](const server_reader&) {
                    // Третья шапка — второй SEND: приложение закрывает соединение.
                    if (++heads == 3)
                        session.stop();
                });
            };
            std::string piece;
            for (std::size_t at = 0; at < wire.size(); at += step)
            {
                piece.assign(wire.substr(at, step));
                check(!reader.feed(piece.data(), piece.size(), on_frame, on_head), "разбор с шапками");
            }
            check(heads == 3 && log.events == std::vector<std::string>{"connect", "send /a receipt[] 20"}, "после stop() из шапки хуки молчат");
        }
    }
    // SEND через сессию: два обхода заголовков, как и при прямом prepare_send.
    {
        const std::string wire = connect + "SEND\ndestination:/q\nx-a:1\nreceipt:r\n\nhi" + nul;
        server_session session;
        counting_hooks hooks;
        server_reader reader;
        int passes = -1;
        check(!reader.feed(wire.data(), wire.size(), [&](const server_reader& f) {
            const counting_reader counted{f};
            session.on_frame(counted, hooks);
            if (f.cmd() == server_command::send)
                passes = counted.passes;
        }), "разбор");
        check(passes == 2 && std::string_view(hooks.record.data(), hooks.size) == "x-a:1\ncontent-length:2\n\nhi" + nul, "SEND через сессию: два обхода");
    }
}

// Кадр без экранирования, у которого строки со спецсимволами лежат во входе целиком.
struct literal_frame
{
    std::string_view line = "x-slash:p\\q\nx-next:1\n";
    bool raw_headers() const noexcept { return true; }
    template<class F>
    void each_header(F&& fn) const
    {
        fn(header{line.substr(0, 7), line.substr(8, 3), false, true});
        fn(header{line.substr(12, 6), line.substr(19, 1), false, true});
    }
};

// Пересылка кадра между режимами заголовков: CONNECT и CONNECTED без экранирования, остальные с ним. Текст значения
// после повторного чтения тот же при любом сочетании.
static void test_forward_modes()
{
    const std::string nul(1, '\0');
    const std::string note = "a:b\\c";
    const auto source_wire = [&](std::string_view cmd) {
        // x-slash: только обратная косая черта. В кадре без экранирования такое значение лежит во входе строкой,
        // и копировать его блоком в кадр с экранированием нельзя.
        return std::string(cmd) + "\nx-plain:1\nx-note:" + (cmd == "CONNECT" ? "a:b\\c" : "a\\cb\\\\c") + "\nx-slash:"
            + (cmd == "CONNECT" ? "p\\q" : "p\\\\q") + "\n\n" + nul;
    };
    for (const std::string_view from : {"CONNECT"sv, "STOMP"sv})
    {
        for (const std::string_view to : {"CONNECT"sv, "STOMP"sv})
        {
            const auto wire = source_wire(from);
            for (std::size_t step = 1; step <= wire.size(); ++step)
            {
                server_reader source;
                string_out out;
                std::string piece;
                for (std::size_t at = 0; at < wire.size(); at += step)
                {
                    piece.assign(wire.substr(at, step));
                    check(!source.feed(piece.data(), piece.size(), [&](const server_reader& f) {
                        check(f.find("x-note").val == note, "текст значения в источнике");
                        write_forward(out, to, {{"x-extra", "east:1"}}, f, [](std::string_view) { return false; }, {});
                    }), "разбор источника");
                }
                server_reader destination;
                int frames = 0;
                check(!destination.feed(out.data.data(), out.data.size(), [&](const server_reader& f) {
                    ++frames;
                    check(f.find("x-note").val == note && f.find("x-plain").val == "1", "пересланное значение читается тем же текстом");
                    check(f.find("x-slash").val == "p\\q", "значение с обратной косой чертой читается тем же текстом");
                    check(f.find("x-extra").val == "east:1", "добавленное значение читается тем же текстом");
                }) && frames == 1, "разбор пересланного кадра");
                if (step == wire.size())
                {
                    const std::string expect = to == "CONNECT"
                        ? "CONNECT\nx-extra:east:1\nx-plain:1\nx-note:a:b\\c\nx-slash:p\\q\ncontent-length:0\n\n" + nul
                        : "STOMP\nx-extra:east\\c1\nx-plain:1\nx-note:a\\cb\\\\c\nx-slash:p\\\\q\ncontent-length:0\n\n" + nul;
                    check(out.data == expect, "байты пересланного кадра");
                }
            }
        }
    }
    // Запись не полагается на то, что парсер уносит значения со спецсимволами в свой буфер: даже если буквальная
    // строка лежит во входе целиком (wire), в кадр с экранированием она идёт через экранирование, а не блоком.
    {
        const literal_frame frame;
        std::string to(64, '\xee');
        to.resize(static_cast<std::size_t>(put_app_headers(to.data(), frame, [](std::string_view) { return false; }) - to.data()));
        check(to == "x-slash:p\\\\q\nx-next:1\n", "буквальная строка из входа экранируется при записи в кадр с экранированием");
    }
    // Кадры полями: команда без экранирования пишет текст как есть, в списочной и в типизированной форме.
    string_out out;
    write_frame(out, "CONNECTED", {{"server", "x:y"}});
    write_frame(out, "CONNECT", header::login("a:b"), header::passcode("p\\q"));
    write_frame(out, "STOMP", header::login("a:b"), header::passcode("p\\q"));
    check(out.data == "CONNECTED\nserver:x:y\n\n" + nul + "CONNECT\nlogin:a:b\npasscode:p\\q\n\n" + nul
            + "STOMP\nlogin:a\\cb\npasscode:p\\\\q\n\n" + nul, "экранирование по команде кадра");
}

static void test_server_session()
{
    const std::string nul(1, '\0');
    const std::string connect = "CONNECT\naccept-version:1.2\nhost:h\n\n" + nul;
    using events = std::vector<std::string>;
    struct scenario
    {
        const char* name;
        std::string wire;
        events expect;
        bool connected, stopped;
    };
    const std::vector<scenario> table = {
        {"обычный путь", connect + "SEND\ndestination:/q\nreceipt:r\\c1\nx-a:1\n\nhi" + nul + "SUBSCRIBE\ndestination:/q\nid:s1\nreceipt:r1\n\n" + nul
                + "UNSUBSCRIBE\nid:s1\nreceipt:r2\n\n" + nul + "DISCONNECT\nreceipt:bye\n\n" + nul + "SEND\ndestination:/late\n\n" + nul,
            {"connect", "send /q receipt[r\\c1] 27", "subscribe /q s1", "unsubscribe s1", "disconnect [bye]"}, true, true},
        {"команда STOMP — тот же вход", "STOMP\naccept-version:1.2\n\n" + nul + "SEND\ndestination:/q\n\n" + nul,
            {"connect", "send /q receipt[] 19"}, true, false},
        // До входа любая команда, кроме CONNECT, отклоняется без receipt; отказ один, дальше кадры не идут.
        {"SEND до входа", "SEND\ndestination:/q\nreceipt:r\n\n" + nul + connect + "SEND\ndestination:/q\n\n" + nul,
            {"refuse method not implemented []"}, false, true},
        {"SUBSCRIBE до входа", "SUBSCRIBE\ndestination:/q\nid:1\nreceipt:r\n\n" + nul + "SUBSCRIBE\ndestination:/q\nid:2\n\n" + nul,
            {"refuse method not implemented []"}, false, true},
        {"ACK до входа", "ACK\nid:1\n\n" + nul, {"refuse method not implemented []"}, false, true},
        {"повторный CONNECT", connect + connect + connect, {"connect", "refuse already connected []"}, true, true},
        {"SEND без адреса", connect + "SEND\nreceipt:r\n\nx" + nul, {"connect", "refuse destination empty []"}, true, true},
        {"SEND с пустым адресом", connect + "SEND\ndestination:\nreceipt:r\n\n" + nul, {"connect", "refuse destination empty []"}, true, true},
        {"SUBSCRIBE без адреса", connect + "SUBSCRIBE\nid:1\nreceipt:r\\c1\n\n" + nul, {"connect", "refuse destination empty [r\\c1]"}, true, true},
        {"SUBSCRIBE без id", connect + "SUBSCRIBE\ndestination:/q\nreceipt:r2\n\n" + nul, {"connect", "refuse subscribe id empty [r2]"}, true, true},
        {"UNSUBSCRIBE без id доходит до хука", connect + "UNSUBSCRIBE\nreceipt:r\n\n" + nul, {"connect", "unsubscribe "}, true, false},
        {"DISCONNECT без квитанции", connect + "DISCONNECT\n\n" + nul + connect, {"connect", "disconnect []"}, true, true},
        {"неизвестная команда после входа", connect + "ACK\nid:1\nreceipt:r\n\n" + nul + "SEND\ndestination:/q\n\n" + nul,
            {"connect", "refuse method not implemented []"}, true, true},
    };
    for (const auto& s : table)
    {
        for (const std::size_t step : {std::size_t{1}, std::size_t{7}, s.wire.size()})
        {
            server_session session;
            session_log log;
            run_session(session, log, s.wire, step);
            if (log.events != s.expect)
            {
                std::fprintf(stderr, "сценарий «%s», шаг %zu:\n", s.name, step);
                for (const auto& e : log.events)
                    std::fprintf(stderr, "  %s\n", e.c_str());
            }
            check(log.events == s.expect, s.name);
            check(session.connected() == s.connected && session.stopped() == s.stopped, "состояние сессии");
        }
    }
    // Хук отклоняет вход: клиент не вошёл, отказ один.
    {
        server_session session;
        session_log log;
        log.connect_reason = refusal::not_implemented;
        run_session(session, log, connect + "SEND\ndestination:/q\n\n" + nul, 1);
        check(log.events == events{"connect", "refuse method not implemented []"} && !session.connected() && session.stopped(), "хук отклонил вход");
    }
    // Отказы хуков холодных команд несут первый receipt.
    {
        server_session session;
        session_log log;
        log.subscribe_reason = refusal::subscribe_id_in_use;
        run_session(session, log, connect + "SUBSCRIBE\ndestination:/q\nid:s\nreceipt:r\\c1\nreceipt:late\n\n" + nul + "SUBSCRIBE\ndestination:/q\nid:s\n\n" + nul, 1);
        check(log.events == events{"connect", "subscribe /q s", "refuse subscribe id in use [r\\c1]"}, "занятый id подписки");
    }
    {
        server_session session;
        session_log log;
        log.unsubscribe_reason = refusal::subscription_not_found;
        run_session(session, log, connect + "UNSUBSCRIBE\nid:none\nreceipt:r4\n\n" + nul, 1);
        check(log.events == events{"connect", "unsubscribe none", "refuse subscription not found [r4]"}, "подписки нет");
    }
    // Хук остальных команд: команда доходит до приложения, оно может её отклонить.
    {
        server_session session;
        session_log_other log;
        run_session(session, log, connect + "ACK\nid:1\n\n" + nul + "NACK\nid:1\n\n" + nul + "SEND\ndestination:/q\n\n" + nul, 1);
        check(log.events == events{"connect", "other ack", "other", "send /q receipt[] 19"} && !session.stopped(), "хук остальных команд");
        server_session second;
        session_log_other refused;
        refused.other_reason = refusal::not_implemented;
        run_session(second, refused, connect + "ACK\nid:1\nreceipt:r\n\n" + nul + "ACK\nid:2\n\n" + nul, 1);
        check(refused.events == events{"connect", "other ack", "refuse method not implemented []"} && second.stopped(), "хук остальных команд отклонил");
    }
    // stop(): кадры и шапки в хуки больше не идут.
    {
        server_session session;
        session_log log;
        run_session(session, log, connect, 1);
        int heads = 0;
        server_reader reader;
        session.on_head(reader, [&](const server_reader&) { ++heads; });
        session.stop();
        session.on_head(reader, [&](const server_reader&) { ++heads; });
        run_session(session, log, "SEND\ndestination:/q\n\n" + nul + "DISCONNECT\n\n" + nul, 1);
        check(heads == 1 && log.events == events{"connect"} && session.connected() && session.stopped(), "после stop хуки молчат");
    }
    // Горячий путь через сессию не выделяет память: разбор, допуск, подготовка и запись.
    {
        struct hot
        {
            std::string record = std::string(4096, '\0');
            std::size_t sent{};
            std::optional<refusal> on_connect(const server_reader&) { return std::nullopt; }
            void on_send(const send_message<server_reader>& m)
            {
                if (m.record_bound() <= record.size())
                    sent += m.put_record(record.data());
            }
            std::optional<refusal> on_subscribe(const server_reader&, const subscribe_request&) { return std::nullopt; }
            std::optional<refusal> on_unsubscribe(const server_reader&, const unsubscribe_request&) { return std::nullopt; }
            void on_disconnect(const server_reader&, const service_value&) {}
            void on_refuse(refusal, std::string_view) { check(false, "отказа быть не должно"); }
        };
        const std::string send = "SEND\ndestination:/queue/" + std::string(200, 'd') + "\nreply-to:/temp-queue/a\ntimestamp:1700000000000\nreceipt:"
            + std::string(100, 'r') + "\ncontent-length:256\n\n" + std::string(256, 'b') + nul;
        server_session session;
        hot handler;
        server_reader reader;
        const auto on_frame = [&](const server_reader& f) { session.on_frame(f, handler); };
        check(!reader.feed(connect.data(), connect.size(), on_frame) && !reader.feed(send.data(), send.size(), on_frame), "прогрев");
        const auto before = g_allocations;
        const auto sent = handler.sent;
        for (int i = 0; i != 3; ++i)
            check(!reader.feed(send.data(), send.size(), on_frame), "SEND через сессию");
        check(g_allocations == before && handler.sent == 4 * sent && sent > 256, "SEND через сессию не выделяет память");
    }
}

// Адрес и квитанция SEND отдаются значением: ссылка на член временного prepare_send(f) повисла бы.
static_assert(std::is_same_v<decltype(std::declval<const send_message<server_reader>&>().destination()), service_value>
    && std::is_same_v<decltype(std::declval<const send_message<server_reader>&>().receipt()), service_value>);

// Классификация заголовков SEND считается при сборке и не зависит от того, что лежит за именем.
static_assert(classify_send("destination") == send_field::destination && classify_send("receipt") == send_field::receipt);
static_assert(classify_send("ack") == send_field::drop && classify_send("message-id") == send_field::drop
    && classify_send("transaction") == send_field::drop && classify_send("subscription") == send_field::drop
    && classify_send("content-length") == send_field::drop);
static_assert(classify_send("id") == send_field::app && classify_send("reply-to") == send_field::app && classify_send("") == send_field::app
    && classify_send("Destination") == send_field::app && classify_send("destinatio") == send_field::app
    && classify_send("destinations") == send_field::app && classify_send("receipt-id") == send_field::app
    && classify_send("acx") == send_field::app && classify_send("content-lengtH") == send_field::app);
static_assert(name_is("ack", "ack") && !name_is("ac", "ack") && !name_is("acks", "ack") && !name_is("", "ack") && name_is("", ""));

static void test_server_commands()
{
    const std::string nul(1, '\0');
    const auto parse = [&](std::string frame, auto&& check_frame) {
        frame += nul;
        for (std::size_t step : {std::size_t{1}, frame.size()})
        {
            server_reader reader;
            int frames = 0;
            std::string piece;
            for (std::size_t at = 0; at < frame.size(); at += step)
            {
                piece.assign(frame.substr(at, step));
                check(!reader.feed(piece.data(), piece.size(), [&](const server_reader& f) {
                    ++frames;
                    check_frame(f);
                }), "разбор команды");
            }
            check(frames == 1, "кадр команды получен");
        }
    };
    struct sub_case
    {
        std::string frame;
        std::optional<refusal> reason;
        std::string destination, id, receipt;
    };
    const std::vector<sub_case> subs = {
        {"SUBSCRIBE\ndestination:/q/a\nid:s1\nreceipt:r\nack:client\n\n", std::nullopt, "/q/a", "s1", "r"},
        // Значения в проводном виде: раскодированное экранируется обратно.
        {"SUBSCRIBE\nid:s\\c1\ndestination:/q\\cx\nreceipt:r\\n1\n\n", std::nullopt, "/q\\cx", "s\\c1", "r\\n1"},
        // Действуют первые вхождения, в том числе пустые.
        {"SUBSCRIBE\ndestination:\ndestination:/q\nid:s\nreceipt:r\n\n", refusal::destination_empty, "", "s", "r"},
        {"SUBSCRIBE\nid:s\nreceipt:r\n\n", refusal::destination_empty, "", "s", "r"},
        {"SUBSCRIBE\ndestination:/q\nid:\nid:late\n\n", refusal::subscribe_id_empty, "/q", "", ""},
        {"SUBSCRIBE\ndestination:/q\nreceipt:r1\nreceipt:r2\n\n", refusal::subscribe_id_empty, "/q", "", "r1"},
        // Адрес проверяется раньше id.
        {"SUBSCRIBE\nreceipt:r\n\n", refusal::destination_empty, "", "", "r"},
    };
    for (const auto& c : subs)
        parse(c.frame, [&](const server_reader& f) {
            subscribe_request request;
            check(parse_subscribe(f, request) == c.reason, "SUBSCRIBE: причина отказа");
            check(request.destination == c.destination && request.id == c.id && request.receipt == c.receipt, "SUBSCRIBE: значения");
        });
    // Режим ack: первое вхождение; нет заголовка — auto; значение не из трёх — отказ после адреса и id.
    const std::vector<std::pair<std::string, std::optional<ack_mode>>> modes = {
        {"", ack_mode::automatic}, {"ack:auto\n", ack_mode::automatic}, {"ack:client\n", ack_mode::client},
        {"ack:client-individual\nack:auto\n", ack_mode::individual}, {"ack:\n", std::nullopt}, {"ack:Client\n", std::nullopt},
    };
    for (const auto& [line, mode] : modes)
        parse("SUBSCRIBE\ndestination:/q\nid:s\n" + line + "\n", [&](const server_reader& f) {
            subscribe_request request;
            const auto reason = parse_subscribe(f, request);
            check(mode ? !reason && request.ack == *mode : reason == refusal::ack_mode_unknown, "SUBSCRIBE: режим ack");
        });
    parse("SUBSCRIBE\nack:bad\nid:s\n\n", [&](const server_reader& f) {
        subscribe_request request;
        check(parse_subscribe(f, request) == refusal::destination_empty, "SUBSCRIBE: адрес проверяется раньше ack");
    });
    parse("ACK\nreceipt:r\\c1\nid:2a\nid:late\ntransaction:t\n\n", [&](const server_reader& f) {
        ack_request request;
        check(!parse_ack(f, request) && request.id.text == "2a" && request.receipt.wire() == "r\\c1" && request.transaction.present,
            "ACK: первые id, receipt и transaction");
    });
    parse("NACK\nid:\nid:2a\n\n", [&](const server_reader& f) {
        ack_request request;
        check(parse_ack(f, request) == refusal::ack_id_empty && !request.transaction.present, "NACK: пустой id");
    });
    parse("UNSUBSCRIBE\nreceipt:r\nid:s\\c1\nid:other\n\n", [&](const server_reader& f) {
        unsubscribe_request request;
        parse_unsubscribe(f, request);
        check(request.id == "s\\c1" && request.receipt == "r", "UNSUBSCRIBE: первые id и receipt");
    });
    parse("UNSUBSCRIBE\n\n", [&](const server_reader& f) {
        unsubscribe_request request;
        parse_unsubscribe(f, request);
        check(request.id.empty() && request.receipt.empty(), "UNSUBSCRIBE без полей");
    });
    parse("DISCONNECT\nreceipt:a\\cb\nreceipt:late\n\n", [&](const server_reader& f) {
        const auto receipt = find_receipt(f);
        check(receipt.present && receipt.wire() == "a\\cb", "DISCONNECT: первый receipt в проводном виде");
    });
    parse("DISCONNECT\n\n", [&](const server_reader& f) { check(!find_receipt(f).present, "DISCONNECT без квитанции"); });

    // MESSAGE: начало кадра подписки, номер и запись очереди; байты как у брокера до переноса.
    const auto prefix = message_prefix("s\\c1", "/q/a");
    check(prefix == "MESSAGE\nsubscription:s\\c1\ndestination:/q/a\nmessage-id:", "начало MESSAGE");
    const std::string record = "x-a:1\ncontent-length:2\n\nhi" + nul;
    test_out out;
    write_message(out, prefix, 0x1f, record);
    check(out.data == "MESSAGE\nsubscription:s\\c1\ndestination:/q/a\nmessage-id:1f\nx-a:1\ncontent-length:2\n\nhi" + nul, "кадр MESSAGE");
    std::string head(message_bound(prefix, 27), '\0');
    head.resize(static_cast<std::size_t>(put_message(head.data(), prefix, ~0ull, "x-a:1\ncontent-length:9\n\n") - head.data()));
    check(head == "MESSAGE\nsubscription:s\\c1\ndestination:/q/a\nmessage-id:ffffffffffffffff\nx-a:1\ncontent-length:9\n\n", "шапка MESSAGE");
    const auto f = read_all<client_reader>(out.data, 1);
    check(f.size() == 1 && f[0].cmd == client_command::message && f[0].body == "hi" && value_of(f[0].headers, "subscription") == "s:1"
            && value_of(f[0].headers, "message-id") == "1f", "MESSAGE читается клиентом");
    // С ручным подтверждением: строка ack с номером выдачи следом за message-id.
    test_out acked;
    write_message(acked, prefix, 0x1f, 0x3b, record);
    check(acked.data == "MESSAGE\nsubscription:s\\c1\ndestination:/q/a\nmessage-id:1f\nack:3b\nx-a:1\ncontent-length:2\n\nhi" + nul,
        "кадр MESSAGE с ack");
    std::string acked_head(message_ack_bound(prefix, 27), '\0');
    acked_head.resize(static_cast<std::size_t>(
        put_message(acked_head.data(), prefix, ~0ull, ~0ull, "x-a:1\ncontent-length:9\n\n") - acked_head.data()));
    check(acked_head == "MESSAGE\nsubscription:s\\c1\ndestination:/q/a\nmessage-id:ffffffffffffffff\nack:ffffffffffffffff\nx-a:1\n"
                        "content-length:9\n\n", "шапка MESSAGE с ack в границе");
    const auto fa = read_all<client_reader>(acked.data, 1);
    check(fa.size() == 1 && value_of(fa[0].headers, "ack") == "3b", "MESSAGE с ack читается клиентом");

    // Тексты отказов: их видит клиент в кадре ERROR.
    check(text(refusal::not_implemented) == "method not implemented" && text(refusal::already_connected) == "already connected"
            && text(refusal::destination_empty) == "destination empty" && text(refusal::subscribe_id_empty) == "subscribe id empty"
            && text(refusal::subscribe_id_in_use) == "subscribe id in use" && text(refusal::subscription_not_found) == "subscription not found"
            && text(refusal::body_too_large) == "body too large" && text(refusal::ack_mode_unknown) == "unknown ack mode"
            && text(refusal::ack_id_empty) == "ack id empty", "тексты отказов");
    test_out error;
    write_refusal(error, refusal::destination_empty, "r\\c1");
    write_refusal(error, refusal::not_implemented);
    check(error.data == "ERROR\nmessage:destination empty\nreceipt-id:r\\c1\ncontent-length:0\n\n" + nul
            + "ERROR\nmessage:method not implemented\ncontent-length:0\n\n" + nul, "кадры ERROR");
}

static void test_wire_text()
{
    check(wire_text("a:b", false) == "a:b", "значение как есть");
    check(wire_text("a:b\n\\", true) == "a\\cb\\n\\\\", "экранирование");
    char buffer[32];
    check(std::string_view(buffer, static_cast<std::size_t>(put_hex(buffer, 0) - buffer)) == "0", "hex ноль");
    check(std::string_view(buffer, static_cast<std::size_t>(put_hex(buffer, 0xdeadbeef) - buffer)) == "deadbeef", "hex");
    check(std::string_view(buffer, static_cast<std::size_t>(put_dec(buffer, 1234567) - buffer)) == "1234567", "dec");
    // Число цифр считается по старшему биту: границы степеней десяти и двойки, каждая длина от 1 до 20 цифр.
    const auto dec_ok = [&](std::uint64_t value) {
        return std::string_view(buffer, static_cast<std::size_t>(put_dec(buffer, value) - buffer)) == std::to_string(value);
    };
    for (std::uint64_t value = 0; value != 20000; ++value)
        check(dec_ok(value), "dec: малые числа");
    std::uint64_t power = 1;
    for (int i = 0; i != 20; ++i, power *= 10)
        check(dec_ok(power - 1) && dec_ok(power) && dec_ok(power + 1) && dec_ok(power * 9 / 2), "dec: вокруг степени десяти");
    for (int bit = 0; bit != 64; ++bit)
        check(dec_ok((1ull << bit) - 1) && dec_ok(1ull << bit) && dec_ok((1ull << bit) + 1), "dec: вокруг степени двойки");
    check(dec_ok(~0ull) && dec_ok(1795610067172ull), "dec: предел и метка времени");
}

int main()
{
    test_client_reader_every_split();
    test_client_reader_heartbeat();
    test_commands_by_side();
    test_find();
    test_invalid();
    test_external_body();
    test_write_header();
    test_writer_roundtrip_client_frames();
    test_writer_roundtrip_server_frames();
    test_write_head();
    test_on_head();
    test_forward();
    test_limits();
    test_head_and_unsized_limits();
    test_declared_length();
    test_head_only_divert();
    test_pump_every_split();
    test_borrow_hold();
    test_header_wire_flag();
    test_app_headers_every_split();
    test_write_send_wire();
    test_string_out();
    test_put_escaped_spans();
    test_external_body_whole();
    test_empty_views();
    test_send_wire_service_headers();
    test_app_headers_expected_bytes();
    test_app_headers_without_wire();
    test_string_out_frames();
    test_typed_frame();
    test_header_is();
    test_named_headers();
    test_send_message();
    test_send_no_allocations();
    test_reader_steady_no_allocations();
    test_stage_a_review();
    test_server_session();
    test_server_session_contract();
    test_forward_modes();
    test_server_commands();
    test_wire_text();
    std::printf("stomplay: все проверки прошли\n");
    return 0;
}
