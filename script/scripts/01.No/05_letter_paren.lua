-- ==Meta==
-- @name (a) *
-- @author 邱宗满
-- @date 20260809
-- ==/Meta==


if #input == 0 then
    print("No selection - select the lines to number first.")
    return
end

-- Excel-style base-26 labels: a..z, aa..az, ba..zz, aaa...
local function letter_label(value)
    local chars = {}
    while value > 0 do
        value = value - 1
        chars[#chars + 1] = string.char(97 + value % 26)
        value = math.floor(value / 26)
    end
    local reversed = {}
    for i = #chars, 1, -1 do reversed[#reversed + 1] = chars[i] end
    return table.concat(reversed)
end

local out = {}
local n = 1
local start = 1
while start <= #input do
    local nl = input:find("[\r\n]", start)
    if nl then
        local line = input:sub(start, nl - 1)
        if line:match("^%s*$") then
            out[#out + 1] = line
        else
            out[#out + 1] = "(" .. letter_label(n) .. ") " .. line
            n = n + 1
        end
        local le = nl
        if input:sub(le, le) == "\r" and input:sub(le + 1, le + 1) == "\n" then le = le + 1 end
        out[#out + 1] = input:sub(nl, le)
        start = le + 1
    else
        local line = input:sub(start)
        if not line:match("^%s*$") then
            out[#out + 1] = "(" .. letter_label(n) .. ") " .. line
        else
            out[#out + 1] = line
        end
        start = #input + 1
    end
end
return table.concat(out, "")
