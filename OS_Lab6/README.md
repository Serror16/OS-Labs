# Лабораторная работа № 6–8, вариант 5

Работа выполняется под Windows. Вариант 5: топология 1 (списки), локальный целочисленный словарь, проверка доступности командой `ping id`.

## Структура

- `src/controller.cpp` — управляющий процесс, команды, топология и запуск вычислительных процессов через Win32.
- `src/worker.cpp` — вычислительный процесс, локальный словарь и пересылка сообщений.
- `src/wire.hpp` — формат сообщений и обёртка ZeroMQ.
- `src/CMakeLists.txt` — сборка обоих исполняемых файлов.
- `report/Отчет_ЛР6-8_вариант5.docx` — отчёт; `report/data` — материалы демонстрации, включая снимок Process Monitor.

## Сборка и запуск

Нужны CMake, MinGW-w64 UCRT64 и пакет MSYS2 `mingw-w64-ucrt-x86_64-zeromq`. В PowerShell из папки `OS_Lab6`:

```powershell
$env:PATH = 'C:\msys64\ucrt64\bin;' + $env:PATH
cmake -S src -B build -G 'MinGW Makefiles'
cmake --build build
.\build\lab678_controller.exe
```

Оба исполняемых файла должны находиться рядом: контроллер ищет `lab678_worker.exe` в своей папке. В CLion можно открыть папку `src` как CMake-проект и выбрать UCRT64 toolchain.

## Пример команд

```text
create 10 -1
create 20 10
create 15 20
exec 10 MyVar 5
exec 10 MyVar
ping 15
remove 20
ping 15
quit
```

`create id -1` начинает новый список. `create id parent` вставляет узел после `parent`. `remove id` завершает его процесс и соединяет соседей. `exec` записывает или читает значение в словаре указанного узла. `ping id` возвращает `Ok: 1` для доступного узла и `Ok: 0` для недоступного.
