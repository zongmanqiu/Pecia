# Pecia — editor di testo minimale
> Editor di testo per Windows: estremamente leggero, più schede, apertura istantanea di file di grandi dimensioni, estensioni Lua e anteprima Markdown.

> **🌐 Languages**: [中文](../../README.md) | [繁體中文](README.zh-TW.md) | [English](README.en.md) | [日本語](README.ja.md) | [Deutsch](README.de.md) | [Français](README.fr.md) | [Español](README.es.md) | [Русский](README.ru.md) | [Português-BR](README.pt-BR.md) | **Italiano** | [한국어](README.ko.md) | [العربية](README.ar.md) | [हिन्दी](README.hi.md) | [Indonesia](README.id.md) | [Türkçe](README.tr.md) | [Tiếng Việt](README.vi.md)

---

**⬇️ Scarica 1.3.5: [Gitee](https://gitee.com/qiuzongman/pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**
 | **[GitHub](https://github.com/zongmanqiu/Pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**

> Repo: [Gitee](https://gitee.com/qiuzongman/pecia) | [GitHub](https://github.com/zongmanqiu/Pecia)

> Demo: [Bilibili](https://www.bilibili.com/video/BV144Yo6oEz9/)

## Interfaccia del software

- Anteprima Markdown
  - ![0.MD预览](0.Makrodnw预览.png)
- Multi-scheda
  - ![2.多标签页](1.多标签页.png)
- Barra di stato minimale
  - ![2.极简状态](2.极简状态.png)
- Opzioni
  - ![3.选项](3.选项.png)
- Impostazioni scorciatoie
  - ![4.快捷键](4.快捷键.png)
- Script Lua
  - ![7.Lua脚本](7.Lua脚本.gif)


## Guida rapida

### Requisiti dell'ambiente (oltre al codice sorgente e alle librerie di terze parti)

- Windows 10/11 x64 (1803+; strumenti integrati curl/tar)
- **Visual Studio Build Tools 2022 / VS2022** (con il workload "Desktop development with C++")
  - Lo script `tools/build/msvc_env.bat` **rileva automaticamente** MSVC e Windows SDK (non dipende da vcvars/vswhere/prompt dei sviluppatori; un semplice cmd è sufficiente). È anche possibile specificare percorsi personalizzati tramite le variabili d'ambiente `PECIA_MSVC_ROOT` / `PECIA_SDK_ROOT`.
- **CMake ≥ 3.16** (deve essere presente in PATH; generatore: **NMake Makefiles**, Ninja non necessario)
- **Toolchain Rust** (≥ 1.85, edition 2024; per la compilazione delle librerie FFI mmdr e RaTeX; installabile tramite https://rustup.rs; la prima build richiede connessione a Internet per scaricare le dipendenze da crates.io)
- **Connessione Internet** (solo per la prima build: `2_download.bat` scarica le dipendenze, `4_build_rust.bat` esegue `cargo fetch`)
- **git non necessario** (le dipendenze vengono scaricate con curl e estratte con tar)

### Build (consigliata: doppio clic)

```bat
REM Dopo aver scaricato il sorgente, basta un doppio clic su questo script.
REM Esegue in sequenza: 1 verifica della toolchain → 2 download di 6 librerie di terze parti → 3 applicazione delle patch →
REM 4 cargo fetch + compilazione di due FFI Rust → 5 compilazione FLTK + CMake compila Pecia →
REM predefinito: test senza finestre; PECIA_GUI_TESTS=1 esegue la suite completa (GUI + MCP reale).
REM La durata della prima build dipende dalla rete e dalla potenza della workstation; le build successive sfruttano la cache, con compilazione incrementale + test in ~1-2 minuti.
tools\build\full.bat
```

> Step-by-step build scripts, tests and packaging: see `tools/build/build_readme.md`. Release process: see `docs/RELEASE_CHECKLIST.md`. Architettura (modello di processi/livelli/sottosistemi): consulta la 'Panoramica dell'architettura' all'inizio di `docs/开发指南.md`.

## Struttura delle directory

```
main/
├── CMakeLists.txt  Regole di build (ingresso CMake)
├── main.cpp  Ingresso del programma
├── README.md  Questa documentazione (presentazione del progetto/download/interfaccia/ingresso build)
├── LICENSE  Testo ufficiale letterale di AGPL-3.0 (UTF-8, senza BOM; i termini non devono essere modificati)
├── THIRD-PARTY-NOTICES.md  Avvisi sulle librerie di terze parti (nome/versione/licenza/numero di patch)
├── .gitignore  Regole di esclusione del controllo di versione
├── .gitattributes  Regole di fine riga e attributi di testo
├── AGENTS.md  Router delle regole per collaboratori AI (linee rosse/instradamento delle modifiche)
├── src/  Codice sorgente di tutti i moduli: core / editor / ui / mdview / script / AIChat / agent
├── assets/  Risorse immagine, esempi, lingue, temi e licenze (image / example / lang / theme / licenses)
├── tools/  Script di build, strumenti ausiliari e archivio delle patch (tools/patches)
├── test/  Sorgenti degli unit test
└── docs/  Versioni del README in altre lingue (README.<lang>.md) + screenshot dell'interfaccia
```

## Stack tecnologico

| Componente | Versione | Repository |
|---|---|---|
| C++ | C++17 | — |
| FLTK | 1.4.5 | https://github.com/fltk/fltk |
| Lua | 5.5.1 | https://github.com/lua/lua |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c |
| litehtml | 0.10 | https://github.com/litehtml/litehtml |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb |
| mmdr (mermaid-rs-renderer) | 0.3.1 | crates.io (cargo) |
| RaTeX (rendering formule, integrato) | 0.1.16 | crates.io (cargo) |
| Rust | ≥ 1.85 | https://rustup.rs |
| Build | CMake + NMake Makefiles + MSVC | — |

> Suggerimento: è possibile apportare modifiche locali al codice sorgente delle librerie di terze parti;
> i file modificati devono essere archiviati in `main/tools/patches/<nome_libreria>/` (durante la build
> vengono sovrascritti automaticamente da 3_patch.bat). Aggiornando le versioni, le patch devono essere
> riapplicate (vedere l'esempio in tools/build/FLTK_PATCHES.md).
> mmdr include resvg 0.47 (l'unico rasterizzatore SVG del progetto: sia i diagrammi mermaid che gli SVG delle formule LaTeX vengono rasterizzati in PNG da esso); RaTeX genera solo stringhe SVG e non dipende direttamente da resvg.

---

## Licenza

[GNU AGPL-3.0](../../LICENSE).

Licenze, descrizioni delle modifiche (patch) e obblighi di distribuzione dei componenti di terze parti (FLTK/Lua/PCRE2/md4c/litehtml/stb e crate Rust) sono documentati in [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md).
