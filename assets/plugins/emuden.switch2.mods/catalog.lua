-- SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Switch 2 & Switch title ID extraction, curated GameBanana mappings, and title matching.

local M = {}

-- Curated metadata for top Switch 2 and Switch titles.
-- `gb_id` is pinned where a stable GameBanana game ID is known; titles without a pinned
-- `gb_id` resolve automatically via GameBanana's Game search API using `queries` and cache
-- the resolved ID in den.storage so users can also rematch anytime.
M.TITLES = {
  -- Switch 2 titles
  ["0400486024DEC000"] = {
    name = "The Legend of Zelda: Ocarina of Time",
    gb_id = 26242,
    gb_name = "The Legend of Zelda: Ocarina of Time (Switch 2)",
    queries = { "Ocarina of Time", "The Legend of Zelda Ocarina of Time" },
    platform_hint = "Switch 2",
  },
  ["0400D4201C6EA000"] = {
    name = "Mario Tennis Fever",
    queries = { "Mario Tennis Fever" },
    platform_hint = "Switch 2",
  },
  ["0400C3F00006E000"] = {
    name = "Mario Kart World",
    gb_id = 22152,
    gb_name = "Mario Kart World",
    queries = { "Mario Kart World" },
    platform_hint = "Switch 2",
  },
  ["040074A01BF12000"] = {
    name = "Donkey Kong Bananza",
    gb_id = 23092,
    gb_name = "Donkey Kong Bananza",
    queries = { "Donkey Kong Bananza" },
    platform_hint = "Switch 2",
  },
  ["040077201BE50000"] = {
    name = "Kirby Air Riders",
    queries = { "Kirby Air Riders" },
    platform_hint = "Switch 2",
  },
  ["0400A3A01EE4C000"] = {
    name = "Pokemon Pokopia",
    queries = { "Pokemon Pokopia", "Pokopia" },
    platform_hint = "Switch 2",
  },
  ["04007EF01F8AE000"] = {
    name = "Fire Emblem: Fortune's Weave",
    queries = { "Fire Emblem Fortune's Weave" },
    platform_hint = "Switch 2",
  },
  ["0400245021D2C000"] = {
    name = "Yoshi and the Mysterious Book",
    queries = { "Yoshi and the Mysterious Book" },
    platform_hint = "Switch 2",
  },
  ["0400DDB020648000"] = {
    name = "Cyberpunk 2077: Ultimate Edition",
    queries = { "Cyberpunk 2077" },
    platform_hint = "Switch 2",
  },
  ["040041E0212AE000"] = {
    name = "Fast Fusion",
    queries = { "Fast Fusion" },
    platform_hint = "Switch 2",
  },
  ["04008E001F098000"] = {
    name = "Nintendo Switch Sports Resort",
    queries = { "Nintendo Switch Sports Resort", "Nintendo Switch Sports" },
    platform_hint = "Switch 2",
  },
  ["0400E88025B1A000"] = {
    name = "Star Fox",
    queries = { "Star Fox" },
    platform_hint = "Switch 2",
  },

  -- Top Switch 1 titles (playable via DenNX)
  ["01007EF00011E000"] = {
    name = "The Legend of Zelda: Breath of the Wild",
    gb_id = 5866,
    gb_name = "The Legend of Zelda: Breath of the Wild",
    queries = { "Breath of the Wild" },
    platform_hint = "Switch",
  },
  ["0100F2C0115B6000"] = {
    name = "The Legend of Zelda: Tears of the Kingdom",
    gb_id = 7617,
    gb_name = "The Legend of Zelda: Tears of the Kingdom",
    queries = { "Tears of the Kingdom" },
    platform_hint = "Switch",
  },
  ["0100000000010000"] = {
    name = "Super Mario Odyssey",
    gb_id = 6376,
    gb_name = "Super Mario Odyssey",
    queries = { "Super Mario Odyssey" },
    platform_hint = "Switch",
  },
  ["01006A800016E000"] = {
    name = "Super Smash Bros. Ultimate",
    gb_id = 6498,
    gb_name = "Super Smash Bros. Ultimate",
    queries = { "Super Smash Bros. Ultimate" },
    platform_hint = "Switch",
  },
  ["0100152000022000"] = {
    name = "Mario Kart 8 Deluxe",
    gb_id = 6217,
    gb_name = "Mario Kart 8 Deluxe",
    queries = { "Mario Kart 8 Deluxe" },
    platform_hint = "Switch",
  },
  ["010015100B514000"] = {
    name = "Super Mario Bros. Wonder",
    gb_id = 19049,
    gb_name = "Super Mario Bros. Wonder",
    queries = { "Super Mario Bros. Wonder" },
    platform_hint = "Switch",
  },
  ["01004D300C5AE000"] = {
    name = "Kirby and the Forgotten Land",
    gb_id = 15499,
    gb_name = "Kirby and the Forgotten Land",
    queries = { "Kirby and the Forgotten Land" },
    platform_hint = "Switch",
  },
  ["0100A3D008C5C000"] = {
    name = "Pokemon Scarlet",
    gb_id = 16859,
    gb_name = "Pokemon Scarlet & Violet",
    queries = { "Pokemon Scarlet", "Pokemon Scarlet & Violet" },
    platform_hint = "Switch",
  },
  ["01008F6008C5E000"] = {
    name = "Pokemon Violet",
    gb_id = 16859,
    gb_name = "Pokemon Scarlet & Violet",
    queries = { "Pokemon Violet", "Pokemon Scarlet & Violet" },
    platform_hint = "Switch",
  },
  ["0100ABF008968000"] = {
    name = "Pokemon Sword",
    gb_id = 7675,
    gb_name = "Pokemon Sword & Shield",
    queries = { "Pokemon Sword", "Pokemon Sword & Shield" },
    platform_hint = "Switch",
  },
  ["01008DB008C2C000"] = {
    name = "Pokemon Shield",
    gb_id = 7675,
    gb_name = "Pokemon Sword & Shield",
    queries = { "Pokemon Shield", "Pokemon Sword & Shield" },
    platform_hint = "Switch",
  },
}

local STOP_WORDS = {
  ["the"] = true, ["and"] = true, ["for"] = true, ["of"] = true,
  ["in"] = true, ["to"] = true, ["a"] = true, ["an"] = true,
}

-- Cleans a game title for GameBanana search queries (strips brackets, region/demo tags, accents).
function M.clean_query(name)
  local s = tostring(name or "")
  s = s:gsub("\195\169", "e"):gsub("\195\137", "E") -- é / É
  s = s:gsub("\226\132\162", ""):gsub("\194\174", "") -- ™ / ®
  s = s:gsub("%b[]", " "):gsub("%b()", " ")
  s = s:gsub("[:%-_/]+", " "):gsub("%s+", " "):gsub("^%s+", ""):gsub("%s+$", "")
  return s
end

function M.normalize_key(text)
  return M.clean_query(text):lower():gsub("[^a-z0-9 ]", ""):gsub("%s+", " "):gsub("^%s+", ""):gsub("%s+$", "")
end

-- Reverse-matches a display/file name against curated M.TITLES when a library entry's id
-- does not carry an embedded 16-hex title ID (e.g. filename-hashed Switch 1/2 ROMs).
function M.find_by_name(name, system)
  local key = M.normalize_key(name or "")
  if key == "" then return nil, nil end
  local want_hint = (system == "switch2") and "Switch 2" or (system == "switch" and "Switch" or nil)
  local best_tid, best_entry, best_score = nil, nil, -1
  for tid, entry in pairs(M.TITLES) do
    local score = -1
    local entry_key = M.normalize_key(entry.name or "")
    if entry_key == key then
      score = 100
    else
      for _, q in ipairs(entry.queries or {}) do
        if M.normalize_key(q) == key then
          score = math.max(score, 90)
        end
      end
      if score < 0 and #key >= 6 and entry_key:find(key, 1, true) then
        score = 60
      end
    end
    if score >= 0 then
      if want_hint and entry.platform_hint == want_hint then
        score = score + 20
      end
      if score > best_score then
        best_tid, best_entry, best_score = tid, entry, score
      end
    end
  end
  return best_tid, best_entry
end

-- Extracts a 16-char uppercase hex title ID from EmuDEN library id ("switch2:0400..."),
-- explicit title_id, filename/name, or curated name lookup fallback.
function M.extract_title_id(game)
  if type(game) == "string" then
    local hex = game:match("([0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f])")
    if hex and not hex:match("^0+$") then
      return hex:upper()
    end
    return nil
  end
  if type(game) ~= "table" then return nil end
  for _, text in ipairs({ game.title_id or "", game.id or "", game.name or "" }) do
    local hex = M.extract_title_id(text)
    if hex then
      return hex
    end
  end
  if game.name and game.name ~= "" then
    local tid = M.find_by_name(game.name, game.system)
    if tid then return tid end
  end
  return nil
end

-- Returns curated entry (if known) plus ordered search queries for any Switch 2 / Switch game.
function M.lookup(game)
  local tid = M.extract_title_id(game)
  local entry = tid and M.TITLES[tid] or nil
  if not entry and type(game) == "table" and game.name then
    local name_tid, name_entry = M.find_by_name(game.name, game.system)
    if name_entry then
      tid = tid or name_tid
      entry = name_entry
    end
  end
  local queries, seen = {}, {}
  local function add_query(q)
    local cleaned = M.clean_query(q)
    if cleaned ~= "" and not seen[cleaned:lower()] then
      seen[cleaned:lower()] = true
      queries[#queries + 1] = cleaned
    end
  end
  if entry then
    for _, q in ipairs(entry.queries or {}) do add_query(q) end
  end
  if type(game) == "table" and game.name then
    add_query(game.name)
    -- Also try without leading "The Legend of Zelda:" / "Super " subtitle split for broader search.
    local after_colon = game.name:match(":%s*(.+)$")
    if after_colon and #after_colon >= 4 then add_query(after_colon) end
  end
  return {
    title_id = tid,
    gb_id = entry and entry.gb_id or nil,
    gb_name = entry and (entry.gb_name or entry.name) or nil,
    queries = queries,
    platform_hint = entry and entry.platform_hint or (type(game) == "table" and game.system == "switch2" and "Switch 2" or "Switch"),
  }
end

local function distinctive_tokens(norm)
  local out = {}
  for word in norm:gmatch("%S+") do
    if #word >= 3 and not STOP_WORDS[word] then
      out[#out + 1] = word
    end
  end
  return out
end

-- Scores GameBanana Game search candidates against a library game, preferring exact name
-- matches and Switch 2 / Switch platform editions while rejecting mismatched sequels/spinoffs.
function M.pick_best_game(game, candidates)
  if type(candidates) ~= "table" or #candidates == 0 then return nil end
  local wanted = M.normalize_key(type(game) == "table" and game.name or tostring(game))
  if wanted == "" then return nil end
  local wanted_tokens = distinctive_tokens(wanted)
  local is_sw2 = type(game) == "table" and game.system == "switch2"
  local best, best_score = nil, -1
  for _, item in ipairs(candidates) do
    local title = M.normalize_key(item.name or "")
    local score = 0
    if title == wanted then
      score = score + 100
    elseif title:find(wanted, 1, true) then
      score = score + 75
    elseif #title >= 4 and #title * 10 >= #wanted * 6 and wanted:find(title, 1, true) then
      score = score + 55
    elseif #wanted_tokens > 0 then
      local hits = 0
      for _, word in ipairs(wanted_tokens) do
        if title:find(word, 1, true) then hits = hits + 1 end
      end
      -- Require high token coverage so e.g. "Mario Tennis Fever" does not auto-match "Mario Tennis Aces".
      local ratio = hits / #wanted_tokens
      if (#wanted_tokens == 1 and hits == 1) or (#wanted_tokens >= 2 and hits >= 2 and ratio >= 0.75) then
        score = score + math.floor(ratio * 60)
      end
    end
    if score > 0 then
      local lower_raw = tostring(item.name or ""):lower()
      if is_sw2 and lower_raw:find("switch 2", 1, true) then
        score = score + 25
      elseif lower_raw:find("switch", 1, true) then
        score = score + 10
      elseif is_sw2 and (lower_raw:find("(n64)", 1, true) or lower_raw:find("(wii", 1, true) or
                         lower_raw:find("(3ds)", 1, true) or lower_raw:find("pc port", 1, true)) then
        score = score - 15
      end
      if (item.mod_count or 0) > 0 then
        score = score + 5
      end
      if score > best_score then
        best, best_score = item, score
      end
    end
  end
  if best_score < 40 then return nil end
  return best
end

return M
