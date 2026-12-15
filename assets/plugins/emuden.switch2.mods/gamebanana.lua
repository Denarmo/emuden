-- SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
-- SPDX-License-Identifier: GPL-3.0-or-later

-- GameBanana API v11 client and response parser for Switch 2 & Switch mods.

local M = {}

local API = "https://gamebanana.com/apiv11/"
local CACHE_LIST = 900    -- 15 min for browse/search lists
local CACHE_DETAIL = 1800 -- 30 min for mod profile pages
local CACHE_GAME = 86400  -- 24 h for game search mappings

M.SORTS = {
  popular = "Generic_MostLiked",
  newest = "Generic_Newest",
  updated = "Generic_LatestUpdated",
}

local ALLOWED_DOWNLOAD_HOSTS = {
  ["gamebanana.com"] = true,
  ["files.gamebanana.com"] = true,
}

local ALLOWED_IMAGE_HOSTS = {
  ["images.gamebanana.com"] = true,
  ["gamebanana.com"] = true,
}

function M.urlencode(text)
  return (tostring(text or ""):gsub("[^%w%-%._~]", function(c)
    return string.format("%%%02X", c:byte())
  end))
end

local function strip_nulls(value, depth)
  if type(value) ~= "table" or (depth or 0) > 20 then return value end
  for k, v in pairs(value) do
    if v == den.json.null then
      value[k] = nil
    else
      strip_nulls(v, (depth or 0) + 1)
    end
  end
  return value
end

-- Strips HTML tags and common entities from GameBanana descriptions.
function M.clean_html(text)
  if type(text) ~= "string" or text == "" then return "" end
  local s = text
  s = s:gsub("<[bB][rR]%s*/?>", "\n")
  s = s:gsub("</[pPdDlL][iIvV]?>", "\n")
  s = s:gsub("<[^>]+>", "")
  s = s:gsub("&nbsp;", " "):gsub("&amp;", "&"):gsub("&lt;", "<"):gsub("&gt;", ">")
  s = s:gsub("&quot;", "\""):gsub("&#39;", "'"):gsub("&#x27;", "'")
  s = s:gsub("\r\n", "\n"):gsub("\n\n\n+", "\n\n")
  s = s:gsub("^%s+", ""):gsub("%s+$", "")
  if #s > 1600 then s = s:sub(1, 1597) .. "..." end
  return s
end

function M.format_bytes(bytes)
  local n = tonumber(bytes) or 0
  if n >= 1048576 then
    return string.format("%.1f MB", n / 1048576)
  elseif n >= 1024 then
    return string.format("%.0f KB", n / 1024)
  end
  return string.format("%d B", math.floor(n))
end

local function host_of(url)
  if type(url) ~= "string" then return nil end
  local h = url:match("^https://([^/:?#]+)")
  return h and h:lower() or nil
end

function M.safe_download_url(url)
  local h = host_of(url)
  return h and ALLOWED_DOWNLOAD_HOSTS[h] and url or nil
end

function M.safe_image_url(url)
  local h = host_of(url)
  return h and ALLOWED_IMAGE_HOSTS[h] and url or nil
end

local function extract_preview_images(media)
  local urls = {}
  if type(media) ~= "table" then return urls end
  local images = media._aImages
  if type(images) ~= "table" then return urls end
  for _, img in ipairs(images) do
    if type(img) == "table" and type(img._sBaseUrl) == "string" then
      local file = img._sFile530 or img._sFile220 or img._sFile100 or img._sFile
      if type(file) == "string" and file ~= "" then
        local full = M.safe_image_url(img._sBaseUrl .. "/" .. file)
        if full then urls[#urls + 1] = full end
      end
    end
  end
  return urls
end

local function parse_mod_summary(rec)
  if type(rec) ~= "table" or not rec._idRow then return nil end
  local images = extract_preview_images(rec._aPreviewMedia)
  local category = ""
  if type(rec._aRootCategory) == "table" and rec._aRootCategory._sName then
    category = rec._aRootCategory._sName
  elseif type(rec._aCategory) == "table" and rec._aCategory._sName then
    category = rec._aCategory._sName
  end
  local author = ""
  if type(rec._aSubmitter) == "table" and rec._aSubmitter._sName then
    author = rec._aSubmitter._sName
  end
  return {
    id = tostring(rec._idRow),
    mod_id = "gb-" .. tostring(rec._idRow),
    name = tostring(rec._sName or ("Mod #" .. tostring(rec._idRow))),
    version = tostring(rec._sVersion or ""),
    author = author,
    category = category,
    likes = tonumber(rec._nLikeCount) or 0,
    views = tonumber(rec._nViewCount) or 0,
    updated = tonumber(rec._tsDateModified or rec._tsDateUpdated or rec._tsDateAdded) or 0,
    image = images[1],
    profile_url = type(rec._sProfileUrl) == "string" and rec._sProfileUrl or ("https://gamebanana.com/mods/" .. tostring(rec._idRow)),
  }
end

local function parse_file_entry(f)
  if type(f) ~= "table" or not f._idRow then return nil end
  local filename = tostring(f._sFile or ("file_" .. tostring(f._idRow) .. ".zip"))
  local ext = (filename:match("%.([^.]+)$") or ""):lower()
  local url = M.safe_download_url(f._sDownloadUrl) or ("https://gamebanana.com/dl/" .. tostring(f._idRow))
  local supported = (ext == "zip" or ext == "7z")
  return {
    id = tostring(f._idRow),
    filename = filename,
    ext = ext,
    supported = supported,
    size = tonumber(f._nFilesize) or 0,
    downloads = tonumber(f._nDownloadCount) or 0,
    description = M.clean_html(f._sDescription or ""),
    download_url = url,
    md5 = type(f._sMd5Checksum) == "string" and f._sMd5Checksum or nil,
  }
end

function M.parse_game_search(data)
  local out = {}
  local records = type(data) == "table" and data._aRecords or nil
  if type(records) ~= "table" then return out end
  for _, rec in ipairs(records) do
    if type(rec) == "table" and rec._idRow and rec._sName then
      local icon = M.safe_image_url(rec._sIconUrl)
      if not icon then
        local previews = extract_preview_images(rec._aPreviewMedia)
        icon = previews[1]
      end
      out[#out + 1] = {
        id = tonumber(rec._idRow) or rec._idRow,
        name = tostring(rec._sName),
        icon = icon,
        mod_count = tonumber(rec._nModCount or rec._nSubmissionCount) or 0,
      }
    end
  end
  return out
end

function M.parse_mod_list(data)
  local items = {}
  local records = type(data) == "table" and data._aRecords or nil
  if type(records) == "table" then
    for _, rec in ipairs(records) do
      local parsed = parse_mod_summary(rec)
      if parsed then items[#items + 1] = parsed end
    end
  end
  local meta = type(data) == "table" and data._aMetadata or {}
  local complete = meta._bIsComplete == true or #items == 0
  return {
    items = items,
    total = tonumber(meta._nRecordCount) or #items,
    has_more = not complete,
  }
end

function M.parse_mod_profile(data)
  if type(data) ~= "table" or not data._idRow then return nil end
  local summary = parse_mod_summary(data)
  local images = extract_preview_images(data._aPreviewMedia)
  local screenshots = {}
  for i = 1, math.min(#images, 4) do
    screenshots[i] = images[i]
  end
  local files = {}
  if type(data._aFiles) == "table" then
    for i, f in ipairs(data._aFiles) do
      local parsed = parse_file_entry(f)
      if parsed then
        parsed._order = i
        files[#files + 1] = parsed
      end
    end
  end
  -- Sort supported archives (.zip, .7z) before unsupported (.rar) while keeping API order within each group.
  table.sort(files, function(a, b)
    if a.supported ~= b.supported then return a.supported end
    return a._order < b._order
  end)
  for _, f in ipairs(files) do f._order = nil end
  summary.description = M.clean_html(data._sText or data._sDescription or "")
  summary.screenshots = screenshots
  summary.files = files
  if type(data._aGame) == "table" and data._aGame._idRow then
    summary.game_id = tonumber(data._aGame._idRow) or data._aGame._idRow
    summary.game_name = tostring(data._aGame._sName or "")
  end
  return summary
end

local function fetch_json(url, cache_seconds)
  local resp, why = den.http.get{
    url = url,
    headers = { Accept = "application/json" },
    cache_seconds = cache_seconds,
  }
  if not resp then return nil, tostring(why or "network error") end
  if resp.status == 429 then
    return nil, den.tr("GameBanana rate limit reached; try again in a few minutes.")
  end
  if resp.status ~= 200 then
    return nil, "GameBanana answered HTTP " .. tostring(resp.status)
  end
  local decoded, dec_err = den.json.decode(resp.body or "")
  if not decoded then
    return nil, tostring(dec_err or "GameBanana response was not JSON")
  end
  return strip_nulls(decoded)
end

function M.search_games(query)
  local url = API .. "Util/Search/Results?_sModelName=Game&_sSearchString=" ..
              M.urlencode(query) .. "&_nPage=1&_nPerpage=15"
  local data, why = fetch_json(url, CACHE_GAME)
  if not data then return nil, why end
  return M.parse_game_search(data)
end

function M.list_mods(game_id, sort_key, page)
  local sort_param = M.SORTS[sort_key or "popular"] or M.SORTS.popular
  local p = math.max(1, math.floor(tonumber(page) or 1))
  local url = API .. "Mod/Index?_nPage=" .. tostring(p) ..
              "&_nPerpage=15&_aFilters%5BGeneric_Game%5D=" .. M.urlencode(tostring(game_id)) ..
              "&_sSort=" .. M.urlencode(sort_param)
  local data, why = fetch_json(url, CACHE_LIST)
  if not data then return nil, why end
  return M.parse_mod_list(data)
end

function M.search_mods(query, game_id, page)
  local p = math.max(1, math.floor(tonumber(page) or 1))
  local url = API .. "Util/Search/Results?_sModelName=Mod&_sSearchString=" ..
              M.urlencode(query) .. "&_nPage=" .. tostring(p) .. "&_nPerpage=15"
  if game_id then
    url = url .. "&_idGameRow=" .. M.urlencode(tostring(game_id))
  end
  local data, why = fetch_json(url, CACHE_LIST)
  if not data then return nil, why end
  return M.parse_mod_list(data)
end

function M.mod_profile(gb_mod_id)
  local clean_id = tostring(gb_mod_id or ""):gsub("^gb%-", "")
  if not clean_id:match("^%d+$") then
    return nil, "invalid GameBanana mod id"
  end
  local url = API .. "Mod/" .. clean_id .. "/ProfilePage"
  local data, why = fetch_json(url, CACHE_DETAIL)
  if not data then return nil, why end
  local profile = M.parse_mod_profile(data)
  if not profile then return nil, "could not read mod details from GameBanana" end
  return profile
end

return M
