-- ==Meta==
-- @name Footnote
-- @name.zh-CN 脚注
-- @name.zh-TW 腳註
-- @name.ja 脚注
-- @name.de Fußnote
-- @name.fr Note de bas de page
-- @name.es Nota al pie
-- @name.ru Сноска
-- @name.ko 각주
-- @name.pt-BR Nota de rodapé
-- @name.it Nota a piè di pagina
-- @name.ar حاشية سفلية
-- @name.hi पाद टिप्पणी
-- @name.id Catatan Kaki
-- @name.tr Dipnot
-- @name.vi Chú thích cuối trang
-- @date 20260813
--!param label=1: footnote label (number or text)
--!param text=: footnote text
--!pui.title = Insert Footnote
--!pui.title.zh-CN = 插入脚注
--!pui.title.zh-TW = 標題
--!pui.title.ja = タイトル
--!pui.title.de = Titel
--!pui.title.fr = Titre
--!pui.title.es = Título
--!pui.title.ru = Заголовок
--!pui.title.ko = 제목
--!pui.title.pt-BR = Título
--!pui.title.it = Titolo
--!pui.title.ar = العنوان
--!pui.title.hi = शीर्षक
--!pui.title.id = Judul
--!pui.title.tr = Başlık
--!pui.title.vi = Tiêu đề
--!pui.label = Label
--!pui.label.zh-CN = 标签
--!pui.label.ja = ラベル
--!pui.label.de = Beschriftung
--!pui.label.fr = Étiquette
--!pui.label.es = Etiqueta
--!pui.label.ru = Метка
--!pui.label.ko = 레이블
--!pui.label.pt-BR = Rótulo
--!pui.label.it = Etichetta
--!pui.label.ar = تسمية
--!pui.label.hi = लेबल
--!pui.label.id = Label
--!pui.label.tr = Etiket
--!pui.label.vi = Nhãn
--!pui.text = Text
--!pui.text.zh-CN = 内容
--!pui.text.zh-TW = 文字
--!pui.text.ja = テキスト
--!pui.text.de = Text
--!pui.text.fr = Texte
--!pui.text.es = Texto
--!pui.text.ru = Текст
--!pui.text.ko = 텍스트
--!pui.text.pt-BR = Texto
--!pui.text.it = Testo
--!pui.text.ar = نص
--!pui.text.hi = पाठ
--!pui.text.id = Teks
--!pui.text.tr = Metin
--!pui.text.vi = Văn bản
-- ==/Meta==

-- 插入脚注引用 [^label] 与其定义行。md4c 渲染时定义会自动移到文末。
-- 不使用 return：无选区时 return 会替换整篇文档。选区文字原样保留在
-- 引用前；定义追加到文末，避免截断引用点之后的正文。

local label = params.label or "1"
local text = params.text or ""
local reference = "[^" .. label .. "]"

-- replace_selection 在有选区时替换选区，无选区时插入光标处；两种情况
-- 都把 input 放回去，确保所选正文不丢失。
editor:replace_selection(input .. reference)
local referenceEnd = editor:get_cursor()

-- set_cursor 会把越界位置钳制到缓冲区末尾；INT_MAX 对应当前缓冲区上限。
editor:set_cursor(2147483647)
editor:replace_selection("\n\n[^" .. label .. "]: " .. text)
local definitionEnd = editor:get_cursor()

-- 已填写脚注正文时回到引用处；空正文则留在文末定义的冒号后以便输入。
if text == "" then
    editor:set_cursor(definitionEnd)
else
    editor:set_cursor(referenceEnd)
end
