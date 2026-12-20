# Pecia — минималистичный текстовый редактор
> Текстовый редактор для Windows: предельно лёгкий, несколько вкладок, мгновенное открытие больших файлов, расширения Lua и предпросмотр Markdown.

> **🌐 Languages**: [中文](../../README.md) | [繁體中文](README.zh-TW.md) | [English](README.en.md) | [日本語](README.ja.md) | [Deutsch](README.de.md) | [Français](README.fr.md) | [Español](README.es.md) | **Русский** | [Português-BR](README.pt-BR.md) | [Italiano](README.it.md) | [한국어](README.ko.md) | [العربية](README.ar.md) | [हिन्दी](README.hi.md) | [Indonesia](README.id.md) | [Türkçe](README.tr.md) | [Tiếng Việt](README.vi.md)

---

**⬇️ Скачать 1.3.5: [Gitee](https://gitee.com/qiuzongman/pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**
 | **[GitHub](https://github.com/zongmanqiu/Pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**

> Репозиторий: [Gitee](https://gitee.com/qiuzongman/pecia) | [GitHub](https://github.com/zongmanqiu/Pecia)

> Демо: [Bilibili](https://www.bilibili.com/video/BV144Yo6oEz9/)

## Интерфейс программы

- Предпросмотр Markdown
  - ![0.MD预览](0.Makrodnw预览.png)
- Несколько вкладок
  - ![2.多标签页](1.多标签页.png)
- Минимальная строка состояния
  - ![2.极简状态](2.极简状态.png)
- Настройки
  - ![3.选项](3.选项.png)
- Настройки горячих клавиш
  - ![4.快捷键](4.快捷键.png)
- Сценарии Lua
  - ![7.Lua脚本](7.Lua脚本.gif)


## Быстрый старт

### Требования к среде (помимо исходного кода и сторонних библиотек)

- Windows 10/11 x64 (1803+; встроенные утилиты curl/tar)
- **Visual Studio Build Tools 2022 / VS2022** (с рабочей нагрузкой «Разработка на C++ для Windows»)
  - Скрипт `tools/build/msvc_env.bat` **автоматически определяет** MSVC и Windows SDK (не зависит от vcvars/vswhere/командной строки разработчика; обычный cmd подойдёт). Также можно указать кастомные пути через переменные окружения `PECIA_MSVC_ROOT` / `PECIA_SDK_ROOT`.
- **CMake ≥ 3.16** (должен быть в PATH; генератор — **NMake Makefiles**, Ninja не нужен)
- **Цепочка инструментов Rust** (≥ 1.85, edition 2024; для компиляции FFI-библиотек mmdr и RaTeX; устанавливается через https://rustup.rs; первая сборка требует подключения к интернету для загрузки зависимостей из crates.io)
- **Подключение к интернету** (только при первой сборке: `2_download.bat` загружает зависимости, `4_build_rust.bat` выполняет `cargo fetch`)
- **git не требуется** (зависимости загружаются через curl и распаковываются tar)

### Сборка (рекомендуется: один двойной клик)

```bat
REM После скачивания исходного кода просто дважды щёлкните по этому скрипту.
REM Он последовательно выполняет: 1 проверка цепочки инструментов → 2 загрузка 6 сторонних библиотек → 3 применение патчей →
REM 4 cargo fetch + сборка двух Rust FFI → 5 сборка FLTK + CMake сборка Pecia →
REM по умолчанию: тесты без окон; PECIA_GUI_TESTS=1 запускает полный набор (GUI + реальный MCP).
REM Время первой сборки зависит от сети и мощности ПК; повторные сборки используют кэш, инкрементальная сборка + тесты занимают ~1-2 минуты.
tools\build\full.bat
```

> Step-by-step build scripts, tests and packaging: see `tools/build/build_readme.md`. Release process: see `docs/RELEASE_CHECKLIST.md`. Архитектурный дизайн (модель процессов/слои/подсистемы): см. «Обзор архитектуры» в начале `docs/开发指南.md`.

## Структура каталогов

```
main/
├── CMakeLists.txt  Правила сборки (точка входа CMake)
├── main.cpp  Точка входа программы
├── README.md  Данная документация (описание проекта/загрузка/интерфейс/вход в сборку)
├── LICENSE  Дословный официальный текст AGPL-3.0 (UTF-8, без BOM; условия нельзя изменять)
├── THIRD-PARTY-NOTICES.md  Уведомления о сторонних библиотеках (название/версия/лицензия/число патчей)
├── .gitignore  Правила игнорирования системы контроля версий
├── .gitattributes  Правила окончаний строк и текстовых атрибутов
├── AGENTS.md  Маршрутизатор правил для ИИ-сотрудников (красные линии/маршрутизация изменений)
├── src/  Исходный код всех модулей: core / editor / ui / mdview / script / AIChat / agent
├── assets/  Ресурсы изображений, примеров, языков, тем и лицензий (image / example / lang / theme / licenses)
├── tools/  Скрипты сборки, вспомогательные инструменты и архив патчей (tools/patches)
├── test/  Исходники unit-тестов
└── docs/  Версии README на других языках (README.<lang>.md) + скриншоты интерфейса
```

## Технологический стек

| Компонент | Версия | Репозиторий |
|---|---|---|
| C++ | C++17 | — |
| FLTK | 1.4.5 | https://github.com/fltk/fltk |
| Lua | 5.5.1 | https://github.com/lua/lua |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c |
| litehtml | 0.10 | https://github.com/litehtml/litehtml |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb |
| mmdr (mermaid-rs-renderer) | 0.3.1 | crates.io (cargo) |
| RaTeX (рендеринг формул, встроенный) | 0.1.16 | crates.io (cargo) |
| Rust | ≥ 1.85 | https://rustup.rs |
| Сборка | CMake + NMake Makefiles + MSVC | — |

> Подсказка: допускается локальное изменение сторонних библиотек; изменённые файлы необходимо
> сохранять в `main/tools/patches/<имя_библиотеки>/` (при сборке 3_patch.bat автоматически перезаписывает).
> При обновлении версий необходимо заново применить патчи (см. пример в tools/build/FLTK_PATCHES.md).
> mmdr включает resvg 0.47 (единственный растеризатор SVG в проекте: и диаграммы mermaid, и SVG формул LaTeX растеризуются в PNG именно им); RaTeX только генерирует SVG-строки и напрямую не зависит от resvg.

---

## Лицензия

[GNU AGPL-3.0](../../LICENSE).

Лицензии, описание модификаций (патчей) и обязательства по распространению сторонних компонентов (FLTK/Lua/PCRE2/md4c/litehtml/stb и Rust-крейтов) приведены в [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md).
