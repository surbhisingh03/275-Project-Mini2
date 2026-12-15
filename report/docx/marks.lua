local function esc(t) return (t:gsub('&','&amp;'):gsub('<','&lt;'):gsub('>','&gt;')) end
local function hl(text, color, italic)
  local it = italic and '<w:i/>' or ''
  return pandoc.RawInline('openxml','<w:r><w:rPr><w:b/>'..it..'<w:highlight w:val="'..color..'"/></w:rPr><w:t xml:space="preserve">'..esc(text)..'</w:t></w:r>')
end
local function txt(el)
  if el.t == 'Space' or el.t == 'SoftBreak' then return ' ' end
  return pandoc.utils.stringify(el)
end
function Inlines(inl)
  local out, buf, inside = pandoc.List(), nil, false
  for _, el in ipairs(inl) do
    local t = txt(el)
    if not inside then
      local a = t:find('⟦', 1, true)
      if a and el.t == 'Str' then
        if a > 1 then out:insert(pandoc.Str(t:sub(1, a-1))) end
        buf = t:sub(a); inside = true
      else out:insert(el) end
    else
      buf = buf .. t
    end
    if inside then
      local b = buf:find('⟧', 1, true)
      if b then
        local mark = buf:sub(1, b + #'⟧' - 1)
        local rest = buf:sub(b + #'⟧')
        mark = mark:gsub('⟦','['):gsub('⟧',']')
        out:insert(hl(mark, 'yellow'))
        if #rest > 0 then out:insert(pandoc.Str(rest)) end
        inside = false; buf = nil
      end
    end
  end
  if inside then out:insert(pandoc.Str(buf)) end
  return out
end
function Para(p)
  local s = pandoc.utils.stringify(p)
  if s:sub(1,7) == '[FIGURE' then
    return pandoc.Para({hl(s, 'lightGray', true)})
  end
end
