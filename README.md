# stomplay

Читатели и генераторы кадров STOMP поверх парсера `stomptalk`: кадр собирается сразу в буфере вызывающего
(`reserve`/`commit`), без промежуточной памяти. Большое тело читатель отдаёт мимо разбора, например трубой.

- `include/stomplay/reader.hpp`: `server_reader`, `client_reader`, `feed(data, size, handler[, head])`.
- `include/stomplay/writer.hpp`: `write_frame`, `write_head`, кадры клиента и сервера, перекладка `write_forward`.

Writer принимает выход с методами `char* reserve(std::size_t)` и `commit(std::size_t)`.
Первый даёт непрерывный участок на весь запрос, второй фиксирует фактическое число байтов.
Если команда уже записана в выход, заголовки с именами из настроек добавляются по одному:

```cpp
for (const auto& [key, value] : headers)
    stomplay::write_header(out, key, value);
```

Каждый вызов дописывает строку с ведущим LF, экранирует имя и значение и сохраняет пустое
значение. Строки приложения должны быть действительны до возврата из этого вызова.
Для CONNECT и CONNECTED при ручной сборке передайте допустимое буквальное поле и
`stomplay::escaping::off`. Завершение шапки и тело записываются отдельно.

Зависимость `stomptalk` подмодулем в `deps/`. Внутри другого проекта берётся уже подключённая цель `stomptalk`.

```sh
git clone --recurse-submodules ssh://git@gitlab.ik:2224/dev-libs/stomplay.git
cmake -S stomplay -B stomplay/build && cmake --build stomplay/build -j8 && ctest --test-dir stomplay/build
```
