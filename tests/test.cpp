// Читатели и генераторы кадров: кадры, разрыв между чтениями на любом байте, экранирование, тела с нулями, снятие тела мимо разбора.
#include "stomplay/reader.hpp"
#include "stomplay/writer.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace stomplay;
using namespace std::literals;

static void check(bool ok, const char* what)
{
    if (!ok)
    {
        std::fprintf(stderr, "СБОЙ: %s\n", what);
        std::exit(1);
    }
}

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

static void test_wire_text()
{
    check(wire_text("a:b", false) == "a:b", "значение как есть");
    check(wire_text("a:b\n\\", true) == "a\\cb\\n\\\\", "экранирование");
    char buffer[32];
    check(std::string_view(buffer, static_cast<std::size_t>(put_hex(buffer, 0) - buffer)) == "0", "hex ноль");
    check(std::string_view(buffer, static_cast<std::size_t>(put_hex(buffer, 0xdeadbeef) - buffer)) == "deadbeef", "hex");
    check(std::string_view(buffer, static_cast<std::size_t>(put_dec(buffer, 1234567) - buffer)) == "1234567", "dec");
}

int main()
{
    test_client_reader_every_split();
    test_client_reader_heartbeat();
    test_commands_by_side();
    test_find();
    test_invalid();
    test_external_body();
    test_writer_roundtrip_client_frames();
    test_writer_roundtrip_server_frames();
    test_write_head();
    test_on_head();
    test_forward();
    test_wire_text();
    std::printf("stomplay: все проверки прошли\n");
    return 0;
}
