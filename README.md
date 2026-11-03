# stomplay

Читатели и генераторы кадров STOMP поверх парсера `stomptalk`: кадр собирается сразу в буфере вызывающего
(`reserve`/`commit`), без промежуточной памяти. Большое тело читатель отдаёт мимо разбора, например трубой.

- `include/stomplay/reader.hpp`: `server_reader`, `client_reader`, `feed(data, size, handler[, head])`.
- `include/stomplay/writer.hpp`: `write_frame`, `write_head`, кадры клиента и сервера, перекладка `write_forward`.

Зависимость `stomptalk` подмодулем в `deps/`. Внутри другого проекта берётся уже подключённая цель `stomptalk`.

```sh
git clone --recurse-submodules ssh://git@gitlab.ik:2224/dev-libs/stomplay.git
cmake -S stomplay -B stomplay/build && cmake --build stomplay/build -j8 && ctest --test-dir stomplay/build
```
