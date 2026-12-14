# Pecia — Editor de texto minimalista
> Editor de texto para Windows: extremadamente ligero, múltiples pestañas, apertura instantánea de archivos grandes, extensiones Lua y vista previa de Markdown.

> **🌐 Languages**: [中文](../../README.md) | [繁體中文](README.zh-TW.md) | [English](README.en.md) | [日本語](README.ja.md) | [Deutsch](README.de.md) | [Français](README.fr.md) | **Español** | [Русский](README.ru.md) | [Português-BR](README.pt-BR.md) | [Italiano](README.it.md) | [한국어](README.ko.md) | [العربية](README.ar.md) | [हिन्दी](README.hi.md) | [Indonesia](README.id.md) | [Türkçe](README.tr.md) | [Tiếng Việt](README.vi.md)

---

**⬇️ Descargar 1.3.2: [Gitee](https://gitee.com/qiuzongman/pecia/releases/download/1.3.2/Pecia_x64_1.3.2.zip)**
 ｜ **[GitHub](https://github.com/zongmanqiu/Pecia/releases/download/1.3.2/Pecia_x64_1.3.2.zip)**

> Repo: [Gitee](https://gitee.com/qiuzongman/pecia) | [GitHub](https://github.com/zongmanqiu/Pecia)

> Demo: [Bilibili](https://www.bilibili.com/video/BV144Yo6oEz9/)

## Interfaz del programa

- Vista previa de Markdown
  - ![0.MD预览](0.Makrodnw预览.png)
- Pestañas múltiples
  - ![2.多标签页](1.多标签页.png)
- Barra de estado mínima
  - ![2.极简状态](2.极简状态.png)
- Opciones
  - ![3.选项](3.选项.png)
- Atajos de teclado
  - ![4.快捷键](4.快捷键.png)
- Scripts Lua
  - ![7.Lua脚本](7.Lua脚本.gif)


## Inicio rápido

### Requisitos del entorno (entorno base, sin código fuente ni bibliotecas de terceros)

- Windows 10/11 x64 (versión 1803 o superior, con curl/tar integrados)
- **Visual Studio Build Tools 2022 / VS2022** (con workload de escritorio C++)
  - El script `build/msvc_env.bat` detecta MSVC y Windows SDK **automáticamente** (no depende de vcvars/vswhere/símbolo del sistema de desarrollador; basta con hacer doble clic en cmd). También se pueden usar las variables de entorno `PECIA_MSVC_ROOT` / `PECIA_SDK_ROOT` para rutas de instalación personalizadas
- **CMake ≥ 3.16** (debe estar en PATH; el generador es **NMake Makefiles**, no se necesita Ninja)
- **Cadena de herramientas Rust** (≥ 1.85, soporta edición 2024; para compilar las bibliotecas FFI de renderizado mmdr y RaTeX, instalación vía https://rustup.rs; en la primera compilación se descargan dependencias desde crates.io)
- **Conexión a internet** (solo necesaria para la primera compilación: 2_download.bat descarga dependencias + `cargo fetch` en 4_build_rust.bat obtiene los crates)
- **git no es necesario** (las dependencias se descargan con curl y se descomprimen con tar)

### Compilación (Recomendado: un solo clic)

```bat
REM Después de descargar el código fuente, basta con hacer doble clic en este script.
REM Ejecuta en orden: 1 verificación de la cadena de herramientas → 2 descarga de 6 bibliotecas de terceros → 3 aplicación de parches →
REM 4 cargo fetch + compilación de dos FFI Rust → 5 compilación de FLTK + CMake compila Pecia →
REM predeterminado: pruebas sin ventanas; PECIA_GUI_TESTS=1 ejecuta la suite completa (GUI + MCP real).
REM La duración de la primera compilación depende de la red y el equipo; después se reutiliza la caché, compilación incremental + prueba ≈ 1-2 minutos.
build\full.bat
```

> Step-by-step build scripts, tests and packaging: see `build/build_readme.md`. Release process: see `docs/RELEASE_CHECKLIST.md`. Diseño de arquitectura (modelo de procesos/estratificación/subsistemas): consultar el 'Resumen de arquitectura' al inicio de `开发指南.md`.

## Estructura de directorios

```
main/
├── CMakeLists.txt      Reglas de compilación (punto de entrada CMake)
├── main.cpp            Punto de entrada del programa
├── README.md           Este documento (introducción del proyecto/descarga/interfaz/entrada de compilación)
├── docs/               Versiones del README en otros idiomas (README.<lang>.md) + capturas de pantalla de la interfaz
├── 目录结构说明.md      Especificaciones de directorios y módulos (lectura obligatoria para nuevos desarrolladores)
├── 开发指南.md         Flujo de desarrollo/publicación, resumen de arquitectura y lista de verificación previa al commit
├── AGENTS.md           Convenciones de ingeniería (colaboradores/reglas de IA)
├── HISTORY.md          Historial de versiones (al publicar, añadir una nueva sección de versión arriba; mantener el contenido antiguo sin cambios)
├── LICENSE             Texto oficial literal de AGPL-3.0 (UTF-8, sin BOM; no se pueden modificar los términos)
├── THIRD-PARTY-NOTICES.md  Avisos de bibliotecas de terceros (nombre/versión/licencia/número de parches)
├── licenses/           Textos de licencias de terceros (incluidos crates Rust)
├── .gitignore          Reglas de ignorado del control de versiones
├── .gitattributes      Reglas de fin de línea y atributos de texto
├── core/               Lógica pura (sin UI)
├── editor/             Control de editor
├── ui/                 Ventanas/Diálogos/Barra de herramientas
├── AIChat/             Panel de chat de IA (columna propia) + registro del chat
├── agent/              Endpoint MCP stdio (lista de herramientas del registro del anfitrión)
├── script/             Motor de scripts Lua
├── DOCS_MANIFEST.md    Lista de documentación (verificar tras modificar código, barrera `test_docs`; solo para desarrollo, no se incluye en el EXE)
├── image/              Recursos de imagen (pecia.ico / ai_bot.ico / lua.ico …)
├── test/               Código fuente de pruebas unitarias
├── lang/               Archivos de idioma (16 × .ini)
├── theme/              Archivos de tema (light.ini/dark.ini/cream.ini/mint.ini/ice.ini)
├── example/            Ejemplos de documentación (muestra efectos de renderizado Markdown: diagramas Mermaid, fórmulas LaTeX, imágenes, etc.)
├── patches/            Archivo de modificaciones a fuentes de bibliotecas .thirdparty (se aplican automáticamente al compilar)
├── mdview/             Vista previa de Markdown (panel de vista previa/renderizado HTML, con cabecera FFI mmdr)
└── build/              Scripts de compilación y código fuente auxiliar de build
```

## Pila tecnológica

| Componente | Versión | Repositorio |
|---|---|---|
| C++ | C++17 | — |
| FLTK | 1.4.5 | https://github.com/fltk/fltk |
| Lua | 5.5.1 | https://github.com/lua/lua |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c |
| litehtml | 0.10 | https://github.com/litehtml/litehtml |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb |
| mmdr (mermaid-rs-renderer) | 0.3.1 | crates.io (cargo) |
| RaTeX (renderizado de fórmulas, integrado) | 0.1.16 | crates.io (cargo) |
| Rust | ≥ 1.85 | https://rustup.rs |
| Compilación | CMake + NMake Makefiles + MSVC | — |

> Consejo: se pueden realizar modificaciones locales a las fuentes de bibliotecas de terceros; los archivos modificados completos deben archivarse en `main/patches/<nombre_biblioteca>/` (la compilación los aplica automáticamente via 3_patch.bat). Al actualizar, obtenga la nueva versión desde los repositorios anteriores y re-aplique los parches (ver build/FLTK_PATCHES.md como ejemplo).
> mmdr incluye resvg 0.47 (el único rasterizador SVG del proyecto: tanto los diagramas mermaid como los SVG de fórmulas LaTeX son rasterizados a PNG por él); RaTeX solo genera cadenas SVG y no depende directamente de resvg.

---

## Licencia

[GNU AGPL-3.0](../../LICENSE).

Las licencias, descripciones de parches y obligaciones de distribución de componentes de terceros (FLTK/Lua/PCRE2/md4c/litehtml/stb y crates Rust) se encuentran en [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md).
