# Pecia — अत्यंत सरल पाठ संपादक
> Windows टेक्स्ट एडिटर: अत्यंत हल्का, मल्टी-टैब, बड़ी फ़ाइलें तुरंत खुलती हैं, Lua स्क्रिप्ट एक्सटेंशन, और Markdown पूर्वावलोकन।

> **🌐 Languages**: [中文](../../README.md) | [繁體中文](README.zh-TW.md) | [English](README.en.md) | [日本語](README.ja.md) | [Deutsch](README.de.md) | [Français](README.fr.md) | [Español](README.es.md) | [Русский](README.ru.md) | [Português-BR](README.pt-BR.md) | [Italiano](README.it.md) | [한국어](README.ko.md) | [العربية](README.ar.md) | **हिन्दी** | [Indonesia](README.id.md) | [Türkçe](README.tr.md) | [Tiếng Việt](README.vi.md)

---

**⬇️ डाउनलोड करें 1.3.5: [Gitee](https://gitee.com/qiuzongman/pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**
 ｜ **[GitHub](https://github.com/zongmanqiu/Pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**

> रिपॉज़िटरी: [Gitee](https://gitee.com/qiuzongman/pecia) | [GitHub](https://github.com/zongmanqiu/Pecia)

> डेमो: [Bilibili](https://www.bilibili.com/video/BV144Yo6oEz9/)

## सॉफ़्टवेयर इंटरफ़ेस

- Markdown पूर्वावलोकन
  - ![0.MD预览](0.Makrodnw预览.png)
- मल्टी-टैब
  - ![2.多标签页](1.多标签页.png)
- न्यूनतम स्थिति पट्टी
  - ![2.极简状态](2.极简状态.png)
- विकल्प
  - ![3.选项](3.选项.png)
- शॉर्टकट सेटिंग्स
  - ![4.快捷键](4.快捷键.png)
- Lua स्क्रिप्ट
  - ![7.Lua脚本](7.Lua脚本.gif)


## त्वरित आरंभ

### वातावरण आवश्यकताएँ (मूल वातावरण, स्रोत कोड और तृतीय-पक्ष लाइब्रेरी के अतिरिक्त)

- Windows 10/11 x64 (1803+ या उससे अधिक, अंतर्निहित curl/tar डाउनलोड उपकरण)
- **Visual Studio Build Tools 2022 / VS2022** (C++ डेस्कटॉप वर्कलोड सहित)
  - स्क्रिप्ट में `tools/build/msvc_env.bat` है जो MSVC और Windows SDK **स्वचालित रूप से खोजता** है (vcvars/vswhere/डेवलपर कमांड प्रॉम्प्ट पर निर्भर नहीं, साधारण cmd में डबल-क्लिक करें), या कस्टम इंस्टॉलेशन स्थान निर्दिष्ट करने के लिए वातावरण चर `PECIA_MSVC_ROOT` / `PECIA_SDK_ROOT` का उपयोग करें
- **CMake ≥ 3.16** (PATH में होना चाहिए; जेनरेटर **NMake Makefiles** है, Ninja की आवश्यकता नहीं)
- **Rust टूलचेन** (≥ 1.85, edition 2024 समर्थित; mmdr और RaTeX FFI रेंडरिंग लाइब्रेरी को कंपाइल करने के लिए,
  https://rustup.rs से इंस्टॉल करें, पहली बार बिल्ड करते समय crates.io से निर्भरताएँ खींचने के लिए इंटरनेट कनेक्शन आवश्यक)
- **इंटरनेट कनेक्शन** (केवल पहली बार बिल्ड के लिए आवश्यक: 2_download.bat निर्भरताएँ डाउनलोड करता है + 4_build_rust.bat में `cargo fetch` क्रेट खींचता है)
- **git आवश्यक नहीं** (निर्भरताएँ curl से डाउनलोड और tar से एक्सट्रैक्ट होती हैं)

### बिल्ड (अनुशंसित: डबल-क्लिक से एक कदम)

```bat
REM स्रोत कोड डाउनलोड करने के बाद, बस इस एक स्क्रिप्ट पर डबल-क्लिक करें।
REM या क्रम में चलाता है: 1 टूलचेन जाँच → 2 छह तृतीय-पक्ष लाइब्रेरी डाउनलोड → 3 पैच लागू →
REM 4 cargo fetch + दो Rust FFI कंपाइल → 5 FLTK + CMake Pecia कंपाइल →
REM डिफ़ॉल्ट: विंडो-रहित जाँच; PECIA_GUI_TESTS=1 GUI और वास्तविक MCP सहित पूरी सूची चलाता है।
REM पहली बार का समय इंटरनेट और मशीन पर निर्भर; बाद में कैश पुनः उपयोग, इंक्रीमेंटल कंपाइल + टेस्ट लगभग 1-2 मिनट।
tools\build\full.bat
```

> Step-by-step build scripts, tests and packaging: see `tools/build/build_readme.md`. Release process: see `docs/RELEASE_CHECKLIST.md`. आर्किटेक्चर डिज़ाइन (प्रोसेस मॉडल/लेयरिंग/सबसिस्टम): `docs/开发指南.md` के आरंभ में «आर्किटेक्चर अवलोकन» देखें।

## निर्देशिका संरचना

```
main/
├── CMakeLists.txt  बिल्ड नियम (CMake प्रवेश बिंदु)
├── main.cpp  प्रोग्राम प्रवेश बिंदु
├── README.md  यह दस्तावेड़ (परियोजना परिचय/डाउनलोड/इंटरफ़ेस/बिल्ड प्रवेश)
├── LICENSE  AGPL-3.0 का शब्दशः आधिकारिक पाठ (UTF-8, BOM रहित; शर्तों को संशोधित नहीं किया जा सकता)
├── THIRD-PARTY-NOTICES.md  तृतीय-पक्ष लाइब्रेरी सूचनाएँ (नाम/संस्करण/लाइसेंस/पैच संख्या)
├── .gitignore  संस्करण-नियंत्रण अनदेखा नियम
├── .gitattributes  पंक्ति-अंत और पाठ विशेषता नियम
├── AGENTS.md  AI सहयोगी नियम राउटर (रेड लाइनें/परिवर्तन रूटिंग)
├── src/  सभी मॉड्यूल का स्रोत कोड: core / editor / ui / mdview / script / AIChat / agent
├── assets/  छवि, उदाहरण, भाषा, थीम और लाइसेंस संसाधन (image / example / lang / theme / licenses)
├── tools/  बिल्ड स्क्रिप्ट, सहायक टूल और पैच संग्रह (tools/patches)
├── test/  यूनिट टेस्ट स्रोत कोड
└── docs/  अन्य भाषाओं में README संस्करण (README.<lang>.md) + इंटरफ़ेस स्क्रीनशॉट
```

## तकनीकी स्टैक

| घटक | संस्करण | रिपॉज़िटरी |
|---|---|---|
| C++ | C++17 | — |
| FLTK | 1.4.5 | https://github.com/fltk/fltk |
| Lua | 5.5.1 | https://github.com/lua/lua |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c |
| litehtml | 0.10 | https://github.com/litehtml/litehtml |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb |
| mmdr (mermaid-rs-renderer) | 0.3.1 | crates.io (cargo) |
| RaTeX (फ़ॉर्मूला रेंडरिंग, अंतर्निहित) | 0.1.16 | crates.io (cargo) |
| Rust | ≥ 1.85 | https://rustup.rs |
| बिल्ड | CMake + NMake Makefiles + MSVC | — |

> सुझाव: तृतीय-पक्ष लाइब्रेरी स्रोत पर स्थानीय संशोधन किए जा सकते हैं; संशोधित पूर्ण फ़ाइलें
> `main/tools/patches/<लाइब्रेरी-नाम>/` में संग्रहीत होनी चाहिए (बिल्ड के दौरान 3_patch.bat द्वारा स्वचालित रूप से ओवरराइट), केवल अपूर्ण टेक्स्ट रिकॉर्ड न करें।
> अपग्रेड करते समय ऊपर दी गई रिपॉज़िटरी से नया संस्करण खींचें और पैच पुनः लागू करें (tools/build/FLTK_PATCHES.md में उदाहरण देखें)।
> mmdr में resvg 0.47 सम्मिलित है (परियोजना का एकमात्र SVG रैस्टराइज़र: mermaid आरेख और LaTeX सूत्र SVG दोनों को इसी द्वारा PNG में बदला जाता है); RaTeX केवल SVG स्ट्रिंग उत्पन्न करता है और सीधे resvg पर निर्भर नहीं है।

---

## लाइसेंस

[GNU AGPL-3.0](../../LICENSE)।

तृतीय-पक्ष घटक (FLTK/Lua/PCRE2/md4c/litehtml/stb और Rust crates) के लाइसेंस,
संशोधन (पैच) विवरण और वितरण दायित्व [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md) में देखें।
