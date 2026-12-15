-- SPDX-FileCopyrightText: Copyright 2026 EmuDEN contributors
-- SPDX-License-Identifier: GPL-3.0-or-later

-- Switch 2 Mod Browser: in-app mod store for Switch 2 and Switch titles.
-- Browse and search GameBanana API v11, inspect .zip/.7z archives for selectable sub-mod
-- bundles, install into Atmosphere-style per-title folders, toggle Enable/Disable, revisit
-- selections with "Change mods", and Uninstall cleanly. Supports opening pre-scoped to a
-- single game directly from the game's X-button options menu.

local catalog = den.include("catalog.lua")
local gb = den.include("gamebanana.lua")

local plugin = { actions = {}, catalog = catalog, gb = gb }

local home_filter = ""
local home_tab = "all" -- "all" | "installed"
local scoped_mode = false -- true when opened pre-scoped to one game from its options menu

-- State of the currently opened game hub.
local current = nil
-- { game, title_id, system, gb_game = { id, name }, tab = "popular"|"newest"|"updated"|"installed",
--   query = "", page = 1, mods = {}, has_more = false, installed = {}, installed_by_id = {},
--   error = nil, candidates = {} }

-- State of the currently viewed mod detail page.
local detail = nil -- { profile, installed_entry, busy_label }

-- State of the selective bundle picker / "Change mods" page.
local picker = nil
-- { mode = "install"|"change", mod_id, name, version, source, archive_path,
--   submods = { { id, name, file_count, total_size, has_romfs, has_exefs, has_patches } },
--   selected = { [id] = true } }

local working = false

local function hub_depth()
  return scoped_mode and 1 or 2
end

local function supported_games()
  local out = {}
  for _, game in ipairs(den.library.games{} or {}) do
    if (game.system == "switch2" or game.system == "switch") and not game.hack_of then
      out[#out + 1] = game
    end
  end
  table.sort(out, function(a, b) return a.name:lower() < b.name:lower() end)
  return out
end

local function resolve_title_id(game, explicit_tid)
  local tid = explicit_tid and catalog.extract_title_id(explicit_tid) or nil
  if tid then return tid end
  tid = catalog.extract_title_id(game)
  if tid then return tid end
  if type(game) == "table" and game.id then
    local saved = den.storage.get("title_id:" .. tostring(game.id))
    if type(saved) == "string" then
      return catalog.extract_title_id(saved)
    end
  end
  return nil
end

local function refresh_installed(game, title_id)
  if not title_id then return {}, {} end
  local list = den.mods.list_installed(game.system, title_id) or {}
  local by_id = {}
  for _, item in ipairs(list) do
    by_id[item.mod_id] = item
  end
  return list, by_id
end

local function count_enabled(list)
  local active = 0
  for _, m in ipairs(list or {}) do
    if m.enabled then active = active + 1 end
  end
  return active
end

local function safe_download_name(mod_id, file)
  local ext = (file.ext == "7z") and ".7z" or ".zip"
  local clean = tostring(mod_id):gsub("[^%w%._%-]", "_")
  local fid = tostring(file.id or "0"):gsub("[^%w]", "")
  return clean .. "_" .. fid .. ext
end

local function submod_tags(sub)
  local tags = {}
  if sub.has_romfs then tags[#tags + 1] = "romfs" end
  if sub.has_exefs then tags[#tags + 1] = "exefs" end
  if sub.has_patches then tags[#tags + 1] = "patches" end
  if #tags == 0 then return "" end
  return table.concat(tags, ", ")
end

local function selected_list(map, submods)
  local out = {}
  for _, sub in ipairs(submods or {}) do
    if map[sub.id] then out[#out + 1] = sub.id end
  end
  return out
end

-- --------------------------------------------------------------------------- Home page

local function home_page()
  local games = supported_games()
  local body = {}
  local shown = 0
  local filter_lower = home_filter:lower()

  for _, game in ipairs(games) do
    local tid = resolve_title_id(game)
    local installed = refresh_installed(game, tid)
    local active = count_enabled(installed)
    local total = #installed
    local matches_tab = (home_tab == "all") or (total > 0)
    local matches_filter = (filter_lower == "") or (game.name:lower():find(filter_lower, 1, true) ~= nil)
    if matches_tab and matches_filter then
      local status
      if active > 0 then
        status = den.tr("{} active", tostring(active))
      elseif total > 0 then
        status = den.tr("{} installed", tostring(total))
      else
        status = den.tr("Browse")
      end
      local sys_label = game.system == "switch2" and "Switch 2" or "Switch"
      body[#body + 1] = {
        type = "row",
        id = "game-" .. game.id,
        label = game.name,
        value = sys_label .. " · " .. status,
        image = game.cover or ("game:" .. game.id),
        action = "open_game",
        arg = game.id,
      }
      shown = shown + 1
    end
  end

  if shown == 0 then
    if home_tab == "installed" then
      body[#body + 1] = {
        type = "empty",
        title = den.tr("No games with installed mods"),
        text = den.tr("Open a game to browse and install mods from GameBanana."),
      }
    else
      body[#body + 1] = {
        type = "empty",
        title = den.tr("No Switch 2 or Switch games found"),
        text = den.tr("Add Switch 2 or Switch games to your library to browse and install mods for them."),
      }
    end
  end

  return {
    title = den.tr("Switch 2 Mod Browser"),
    subtitle = den.tr("Browse and install mods from GameBanana"),
    search = {
      placeholder = den.tr("Filter games or search GameBanana"),
      value = home_filter,
      action = "home_search",
    },
    chips = {
      action = "home_tab",
      items = {
        { id = "all", label = den.tr("My Games"), selected = home_tab == "all" },
        { id = "installed", label = den.tr("With Mods"), selected = home_tab == "installed" },
      },
    },
    body = body,
  }
end

-- --------------------------------------------------------------------------- Game match page

local function game_match_page()
  local body = {
    { type = "text", text = den.tr("Which GameBanana game is {}?", current.game.name) },
  }
  for i, item in ipairs(current.candidates or {}) do
    body[#body + 1] = {
      type = "row",
      id = "gbgame-" .. tostring(i),
      label = item.name,
      value = item.mod_count and item.mod_count > 0 and (tostring(item.mod_count) .. " mods") or "",
      image = item.icon,
      action = "pick_gb_game",
      arg = i,
    }
  end
  if #(current.candidates or {}) == 0 then
    body[#body + 1] = { type = "empty", title = den.tr("No matching games on GameBanana") }
  end
  body[#body + 1] = {
    type = "input",
    id = "gb_game_query",
    label = den.tr("Search GameBanana games"),
    value = current.game.name,
    action = "search_gb_games",
  }
  body[#body + 1] = {
    type = "button",
    id = "search-mods-directly",
    label = den.tr("Search mods directly"),
    action = "search_mods_directly",
  }
  return { title = current.game.name, body = body }
end

-- --------------------------------------------------------------------------- Game mod hub page

local function hub_page()
  local installed_count = #(current.installed or {})
  local subtitle = current.gb_game and current.gb_game.name or current.game.name
  local chips = {
    action = "hub_tab",
    items = {
      { id = "popular", label = den.tr("Popular"), selected = current.tab == "popular" },
      { id = "newest", label = den.tr("Newest"), selected = current.tab == "newest" },
      { id = "updated", label = den.tr("Updated"), selected = current.tab == "updated" },
      {
        id = "installed",
        label = installed_count > 0 and den.tr("Installed ({})", tostring(installed_count)) or den.tr("Installed"),
        selected = current.tab == "installed",
      },
    },
  }

  local body = {}
  if current.tab == "installed" then
    if installed_count == 0 then
      body[#body + 1] = {
        type = "empty",
        title = den.tr("No installed mods for this game yet."),
        button = { label = den.tr("Popular"), action = "hub_tab", arg = "popular" },
      }
    else
      for _, mod in ipairs(current.installed) do
        local sub_info = ""
        if #(mod.available_submods or {}) > 1 then
          sub_info = string.format(" · %d/%d", #(mod.selected_submods or {}), #mod.available_submods)
        end
        body[#body + 1] = {
          type = "row",
          id = "inst-" .. mod.mod_id,
          label = mod.name,
          value = (mod.enabled and den.tr("Enabled") or den.tr("Disabled")) .. sub_info,
          action = "open_installed",
          arg = mod.mod_id,
        }
      end
    end
  else
    if current.error then
      body[#body + 1] = { type = "empty", title = den.tr("No mods found"), text = current.error }
    elseif #(current.mods or {}) == 0 then
      body[#body + 1] = {
        type = "empty",
        title = den.tr("No mods found"),
        text = den.tr("Try another search or switch the matched GameBanana game."),
        button = { label = den.tr("Change GameBanana game"), action = "rematch_gb_game" },
      }
    else
      local tiles = {}
      for _, mod in ipairs(current.mods) do
        local inst = current.installed_by_id[mod.mod_id]
        local badge = nil
        if inst then
          badge = inst.enabled and den.tr("Enabled") or den.tr("Disabled")
        end
        local sub_parts = {}
        if mod.author ~= "" then sub_parts[#sub_parts + 1] = mod.author end
        if mod.likes > 0 then sub_parts[#sub_parts + 1] = tostring(mod.likes) .. " likes" end
        if mod.category ~= "" then sub_parts[#sub_parts + 1] = mod.category end
        tiles[#tiles + 1] = {
          type = "tile",
          id = "mod-" .. mod.id,
          title = mod.name,
          subtitle = table.concat(sub_parts, " · "),
          image = mod.image,
          aspect = 1.6,
          badge = badge,
          action = "open_mod",
          arg = mod.id,
        }
      end
      body[#body + 1] = {
        type = "grid",
        id = "mod-grid",
        items = tiles,
        columns = 3,
        more_action = current.has_more and "load_more" or nil,
      }
      if current.has_more then
        body[#body + 1] = { type = "button", id = "more-btn", label = den.tr("Load more"), action = "load_more" }
      end
    end
    body[#body + 1] = {
      type = "button",
      id = "rematch-btn",
      label = den.tr("Change GameBanana game"),
      action = "rematch_gb_game",
    }
    if scoped_mode then
      body[#body + 1] = {
        type = "button",
        id = "all-games-btn",
        label = den.tr("All Games"),
        action = "show_all_games",
      }
    end
  end

  return {
    title = current.game.name,
    subtitle = subtitle,
    search = {
      placeholder = den.tr("Search mods"),
      value = current.query,
      action = "search_mods",
    },
    chips = chips,
    body = body,
  }
end

-- --------------------------------------------------------------------------- Installed mod detail

local function installed_mod_page(mod)
  local facts = {
    { label = den.tr("Status"), value = mod.enabled and den.tr("Enabled") or den.tr("Disabled") },
  }
  if mod.version and mod.version ~= "" then
    facts[#facts + 1] = { label = den.tr("Version"), value = mod.version }
  end
  if #(mod.selected_submods or {}) > 0 then
    facts[#facts + 1] = { label = den.tr("Sub-mods"), value = table.concat(mod.selected_submods, ", ") }
  end
  local buttons = {
    {
      id = "toggle-btn",
      label = mod.enabled and den.tr("Disable") or den.tr("Enable"),
      action = "toggle_installed",
      arg = mod.mod_id,
    },
  }
  if mod.can_change_mods then
    buttons[#buttons + 1] = {
      id = "change-mods-btn",
      label = den.tr("Change mods"),
      action = "open_change_mods",
      arg = mod.mod_id,
    }
  end
  buttons[#buttons + 1] = {
    id = "uninstall-btn",
    label = den.tr("Uninstall"),
    action = "uninstall_mod",
    arg = mod.mod_id,
  }
  return {
    title = mod.name,
    subtitle = current.game.name,
    body = {
      {
        type = "detail",
        id = "installed-detail",
        title = mod.name,
        subtitle = current.game.name,
        image = current.game.cover or ("game:" .. current.game.id),
        facts = facts,
        text = mod.source or "",
        buttons = buttons,
      },
    },
  }
end

-- --------------------------------------------------------------------------- GameBanana mod detail

local function mod_detail_page()
  local p = detail.profile
  local inst = current.installed_by_id[p.mod_id]
  local facts = {}
  if p.author ~= "" then facts[#facts + 1] = { label = den.tr("Author"), value = p.author } end
  if p.version ~= "" then facts[#facts + 1] = { label = den.tr("Version"), value = p.version } end
  if p.category ~= "" then facts[#facts + 1] = { label = den.tr("Category"), value = p.category } end
  facts[#facts + 1] = { label = den.tr("Likes"), value = tostring(p.likes) }
  facts[#facts + 1] = {
    label = den.tr("Status"),
    value = inst and (inst.enabled and den.tr("Enabled") or den.tr("Disabled")) or den.tr("Not installed"),
  }
  if inst and #(inst.selected_submods or {}) > 0 then
    facts[#facts + 1] = { label = den.tr("Sub-mods"), value = table.concat(inst.selected_submods, ", ") }
  end

  local buttons = {}
  if not detail.busy_label then
    if inst then
      buttons[#buttons + 1] = {
        id = "detail-toggle",
        label = inst.enabled and den.tr("Disable") or den.tr("Enable"),
        action = "toggle_installed",
        arg = inst.mod_id,
      }
      if inst.can_change_mods then
        buttons[#buttons + 1] = {
          id = "detail-change-mods",
          label = den.tr("Change mods"),
          action = "open_change_mods",
          arg = inst.mod_id,
        }
      end
      buttons[#buttons + 1] = {
        id = "detail-uninstall",
        label = den.tr("Uninstall"),
        action = "uninstall_mod",
        arg = inst.mod_id,
      }
    elseif #(p.files or {}) > 0 and p.files[1].supported then
      buttons[#buttons + 1] = {
        id = "quick-install",
        label = den.tr("Download & Install"),
        action = "download_file",
        arg = 1,
      }
    end
  end

  local body = {
    {
      type = "detail",
      id = "mod-detail",
      title = p.name,
      subtitle = current.game.name,
      image = p.image,
      aspect = 1.6,
      screenshots = p.screenshots,
      facts = facts,
      text = p.description,
      buttons = buttons,
    },
  }
  if detail.busy_label then
    body[#body + 1] = { type = "progress", id = "progress", label = detail.busy_label, fraction = -1 }
  end
  if #(p.files or {}) > 0 then
    body[#body + 1] = { type = "text", style = "heading", text = den.tr("Downloads") }
    for i, file in ipairs(p.files) do
      local label = file.filename
      local value = gb.format_bytes(file.size)
      if not file.supported then
        value = value .. " · " .. file.ext:upper() .. " (unsupported)"
      elseif file.downloads > 0 then
        value = value .. " · " .. tostring(file.downloads) .. " dl"
      end
      body[#body + 1] = {
        type = "row",
        id = "file-" .. tostring(i),
        label = label,
        value = value,
        action = "download_file",
        arg = i,
      }
      if file.description ~= "" then
        body[#body + 1] = { type = "text", style = "caption", text = file.description }
      end
    end
  end
  return { title = p.name, subtitle = current.game.name, body = body }
end

-- --------------------------------------------------------------------------- Sub-mod picker / Change mods

local function picker_page()
  local chosen = selected_list(picker.selected, picker.submods)
  local body = {
    {
      type = "text",
      style = "heading",
      text = picker.mode == "change"
        and den.tr("Change mods for {}", picker.name)
        or den.tr("Select sub-mods to install"),
    },
  }
  for _, sub in ipairs(picker.submods) do
    local on = picker.selected[sub.id] == true
    local tags = submod_tags(sub)
    local info_parts = {}
    if tags ~= "" then info_parts[#info_parts + 1] = tags end
    if (sub.file_count or 0) > 0 then
      info_parts[#info_parts + 1] = tostring(sub.file_count) .. " files"
    elseif picker.mode == "change" then
      info_parts[#info_parts + 1] = on and den.tr("Enabled") or den.tr("Disabled")
    end
    body[#body + 1] = {
      type = "row",
      id = "submod-" .. sub.id,
      label = (on and "[x] " or "[ ] ") .. (sub.name or sub.id),
      value = table.concat(info_parts, " · "),
      action = "toggle_submod",
      arg = sub.id,
    }
  end
  body[#body + 1] = {
    type = "button",
    id = "picker-select-all",
    label = den.tr("Select all"),
    action = "picker_select_all",
  }
  body[#body + 1] = {
    type = "button",
    id = "picker-confirm",
    label = picker.mode == "change"
      and den.tr("Save changes ({})", tostring(#chosen))
      or den.tr("Install selected ({})", tostring(#chosen)),
    action = "picker_confirm",
    enabled = #chosen > 0,
  }
  return { title = picker.name, subtitle = current.game.name, body = body }
end

-- --------------------------------------------------------------------------- Data loaders

local function load_hub_mods(append)
  if current.tab == "installed" then
    current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
    den.ui.set(hub_page())
    return
  end
  if not append then
    current.page = 1
    current.mods = {}
    current.error = nil
    den.ui.set{
      title = current.game.name,
      subtitle = current.gb_game and current.gb_game.name or "",
      busy = true,
      body = { { type = "progress", label = den.tr("Loading mods"), fraction = -1 } },
    }
  end
  local res, why
  if current.query ~= "" then
    res, why = gb.search_mods(current.query, current.gb_game and current.gb_game.id or nil, current.page)
  elseif current.gb_game and current.gb_game.id then
    res, why = gb.list_mods(current.gb_game.id, current.tab, current.page)
  else
    res, why = gb.search_mods(catalog.clean_query(current.game.name), nil, current.page)
  end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  if not res then
    current.error = why
    current.has_more = false
  else
    current.error = nil
    for _, m in ipairs(res.items or {}) do
      current.mods[#current.mods + 1] = m
    end
    current.has_more = res.has_more == true
  end
  den.ui.set(hub_page())
end

local function resolve_gb_game(game, title_id)
  local cache_key = "gb_game:" .. (title_id or game.id)
  local saved = den.storage.get(cache_key)
  if saved and saved.id then return saved end
  local info = catalog.lookup(game)
  if info.gb_id then
    local resolved = { id = info.gb_id, name = info.gb_name or game.name }
    den.storage.set(cache_key, resolved)
    return resolved
  end
  local last_candidates = {}
  for _, query in ipairs(info.queries) do
    local found = gb.search_games(query)
    if found and #found > 0 then
      last_candidates = found
      local best = catalog.pick_best_game(game, found)
      if best then
        local resolved = { id = best.id, name = best.name }
        den.storage.set(cache_key, resolved)
        return resolved
      end
    end
  end
  return nil, last_candidates
end

local function open_game_hub(found, explicit_tid, push_page)
  local tid = resolve_title_id(found, explicit_tid)
  local installed, by_id = refresh_installed(found, tid)
  detail = nil
  picker = nil
  current = {
    game = found,
    title_id = tid,
    system = found.system,
    tab = "popular",
    query = "",
    page = 1,
    mods = {},
    has_more = false,
    installed = installed,
    installed_by_id = by_id,
    candidates = {},
  }
  local loading = {
    title = found.name,
    busy = true,
    body = { { type = "progress", label = den.tr("Loading mods"), fraction = -1 } },
  }
  if push_page then
    while den.ui.depth() > 1 do den.ui.pop() end
    den.ui.push(loading)
  else
    while den.ui.depth() > 1 do den.ui.pop() end
    den.ui.set(loading)
  end
  local gb_game, candidates = resolve_gb_game(found, tid)
  if gb_game then
    current.gb_game = gb_game
    load_hub_mods(false)
  else
    current.candidates = candidates or {}
    if #current.candidates > 0 then
      den.ui.set(game_match_page())
    else
      -- Fall back directly to searching mods by title name!
      load_hub_mods(false)
    end
  end
end

-- --------------------------------------------------------------------------- Entry points & actions

function plugin.open(args)
  if type(args) == "table" and (args.game_id or args.title_id or args.game_name) then
    local target_id = args.game_id
    local target_tid = args.title_id and catalog.extract_title_id(args.title_id) or nil
    local found = nil
    for _, g in ipairs(supported_games()) do
      if (target_id and g.id == target_id) or (target_tid and resolve_title_id(g) == target_tid) then
        found = g
        break
      end
    end
    if not found then
      found = {
        id = target_id or target_tid or args.game_name,
        name = args.game_name or target_tid or target_id,
        system = (args.system == "switch") and "switch" or "switch2",
        title_id = target_tid,
      }
    end
    scoped_mode = true
    open_game_hub(found, target_tid, false)
    return
  end
  scoped_mode = false
  current = nil
  detail = nil
  picker = nil
  while den.ui.depth() > 1 do den.ui.pop() end
  den.ui.set(home_page())
end

function plugin.resume()
  if not scoped_mode and den.ui.depth() == 1 then
    den.ui.set(home_page())
  elseif current and den.ui.depth() == hub_depth() then
    current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
    den.ui.set(hub_page())
  end
end

function plugin.actions.show_all_games()
  scoped_mode = false
  current = nil
  detail = nil
  picker = nil
  while den.ui.depth() > 1 do den.ui.pop() end
  den.ui.set(home_page())
end

function plugin.actions.home_search(_, value)
  home_filter = value or ""
  den.ui.set(home_page())
end

function plugin.actions.home_tab(_, value)
  home_tab = (value == "installed") and "installed" or "all"
  den.ui.set(home_page())
end

function plugin.actions.open_game(game_id)
  local found
  for _, g in ipairs(supported_games()) do
    if g.id == game_id then found = g break end
  end
  if not found then return end
  scoped_mode = false
  open_game_hub(found, nil, true)
end

function plugin.actions.hub_tab(arg, value)
  if not current then return end
  local tab = (type(arg) == "string" and arg ~= "") and arg or value
  if tab == "popular" or tab == "newest" or tab == "updated" or tab == "installed" then
    current.tab = tab
    load_hub_mods(false)
  end
end

function plugin.actions.search_mods(_, value)
  if not current then return end
  current.query = value or ""
  if current.tab == "installed" then current.tab = "popular" end
  load_hub_mods(false)
end

function plugin.actions.load_more()
  if not current or not current.has_more then return end
  current.page = current.page + 1
  load_hub_mods(true)
end

function plugin.actions.rematch_gb_game()
  if not current then return end
  local q = catalog.clean_query(current.game.name)
  current.candidates = gb.search_games(q) or {}
  den.ui.push(game_match_page())
end

function plugin.actions.search_gb_games(_, value)
  if not current or not value or value == "" then return end
  current.candidates = gb.search_games(value) or {}
  den.ui.set(game_match_page())
end

function plugin.actions.search_mods_directly()
  if not current then return end
  current.gb_game = nil
  if den.ui.depth() > hub_depth() then den.ui.pop() end
  load_hub_mods(false)
end

function plugin.actions.pick_gb_game(index)
  if not current then return end
  local item = current.candidates and current.candidates[index]
  if not item then return end
  current.gb_game = { id = item.id, name = item.name }
  den.storage.set("gb_game:" .. (current.title_id or current.game.id), current.gb_game)
  if den.ui.depth() > hub_depth() then den.ui.pop() end
  load_hub_mods(false)
end

function plugin.actions.open_mod(gb_mod_id)
  if not current then return end
  den.ui.push{
    title = den.tr("Loading mods"),
    busy = true,
    body = { { type = "progress", label = den.tr("Loading mods"), fraction = -1 } },
  }
  local profile, why = gb.mod_profile(gb_mod_id)
  if not profile then
    den.ui.set{ title = current.game.name, body = { { type = "empty", title = den.tr("No mods found"), text = why } } }
    return
  end
  detail = { profile = profile }
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  den.ui.set(mod_detail_page())
end

function plugin.actions.open_installed(mod_id)
  if not current then return end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  local mod = current.installed_by_id[mod_id]
  if not mod then return end
  detail = nil
  den.ui.push(installed_mod_page(mod))
end

local function finish_install(order_meta, archive_path, selected_submods)
  local target_tid = current.title_id or order_meta.detected_title_id
  if not target_tid then
    den.ui.toast("Cannot determine Switch 2 title ID for this game.")
    return false
  end
  local res, why = den.mods.install_archive{
    system = current.system,
    title_id = target_tid,
    mod_id = order_meta.mod_id,
    name = order_meta.name,
    version = order_meta.version or "",
    source = order_meta.source or "",
    archive_path = archive_path,
    selected_submods = selected_submods,
  }
  if not res then
    if why ~= "cancelled" then den.ui.toast(tostring(why)) end
    return false
  end
  if not current.title_id then
    current.title_id = target_tid
    if current.game and current.game.id then
      den.storage.set("title_id:" .. tostring(current.game.id), target_tid)
    end
  end
  den.files.remove(archive_path)
  current.installed, current.installed_by_id = refresh_installed(current.game, target_tid)
  den.ui.toast(den.tr("Installed {}", order_meta.name))
  return true
end

function plugin.actions.download_file(index)
  if not current or not detail or working then return end
  local file = detail.profile.files and detail.profile.files[index]
  if not file then return end
  if not file.supported then
    den.ui.toast(den.tr("RAR archives are not supported; choose a .zip or .7z file."))
    return
  end
  working = true
  local ok, err = pcall(function()
    detail.busy_label = den.tr("Downloading {}", file.filename)
    den.ui.set(mod_detail_page())
    local local_name = safe_download_name(detail.profile.mod_id, file)
    local path, dl_why = den.download{
      url = file.download_url,
      name = local_name,
      on_progress = function(f) den.ui.patch("progress", { fraction = f }) end,
    }
    if not path then
      den.ui.toast(tostring(dl_why))
      detail.busy_label = nil
      den.ui.set(mod_detail_page())
      return
    end

    den.ui.patch("progress", { label = den.tr("Inspecting archive"), fraction = -1 })
    local info, insp_why = den.mods.inspect_archive(path)
    if not info then
      den.files.remove(path)
      den.ui.toast(tostring(insp_why))
      detail.busy_label = nil
      den.ui.set(mod_detail_page())
      return
    end

    detail.busy_label = nil
    local submods = info.submods or {}
    if #submods > 1 then
      -- Multi-variant bundle: let the user pick which sub-mods to install!
      local selected = {}
      for _, s in ipairs(submods) do selected[s.id] = true end
      picker = {
        mode = "install",
        mod_id = detail.profile.mod_id,
        name = detail.profile.name,
        version = detail.profile.version,
        source = detail.profile.profile_url,
        detected_title_id = info.detected_title_id ~= "" and info.detected_title_id or nil,
        archive_path = path,
        submods = submods,
        selected = selected,
      }
      den.ui.set(mod_detail_page())
      den.ui.push(picker_page())
    else
      local only = submods[1] and { submods[1].id } or {}
      finish_install({
        mod_id = detail.profile.mod_id,
        name = detail.profile.name,
        version = detail.profile.version,
        source = detail.profile.profile_url,
        detected_title_id = info.detected_title_id ~= "" and info.detected_title_id or nil,
      }, path, only)
      den.ui.set(mod_detail_page())
    end
  end)
  working = false
  if not ok then error(err, 0) end
end

function plugin.actions.toggle_submod(sub_id)
  if not picker then return end
  picker.selected[sub_id] = not picker.selected[sub_id]
  den.ui.set(picker_page())
end

function plugin.actions.picker_select_all()
  if not picker then return end
  for _, sub in ipairs(picker.submods) do
    picker.selected[sub.id] = true
  end
  den.ui.set(picker_page())
end

function plugin.actions.picker_confirm()
  if not current or not picker or working then return end
  local chosen = selected_list(picker.selected, picker.submods)
  if #chosen == 0 then
    den.ui.toast(den.tr("Select at least one sub-mod."))
    return
  end
  working = true
  local ok, err = pcall(function()
    if picker.mode == "install" then
      local done = finish_install(picker, picker.archive_path, chosen)
      if done then
        picker = nil
        if den.ui.depth() > hub_depth() + 1 then den.ui.pop() end
        if detail then den.ui.set(mod_detail_page()) end
      end
    else
      local res, why = den.mods.update_selection{
        system = current.system,
        title_id = current.title_id,
        mod_id = picker.mod_id,
        selected_submods = chosen,
      }
      if not res then
        den.ui.toast(tostring(why))
        return
      end
      local name = picker.name
      local mod_id = picker.mod_id
      picker = nil
      current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
      den.ui.toast(den.tr("Updated sub-mods for {}", name))
      den.ui.pop()
      if detail and detail.profile.mod_id == mod_id then
        den.ui.set(mod_detail_page())
      elseif current.installed_by_id[mod_id] then
        den.ui.set(installed_mod_page(current.installed_by_id[mod_id]))
      end
    end
  end)
  working = false
  if not ok then error(err, 0) end
end

function plugin.actions.open_change_mods(mod_id)
  if not current then return end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  local mod = current.installed_by_id[mod_id]
  if not mod or #(mod.available_submods or {}) <= 1 then return end
  local submods, selected = {}, {}
  for _, id in ipairs(mod.available_submods) do
    submods[#submods + 1] = { id = id, name = id:gsub("_", " "), file_count = 0 }
  end
  for _, id in ipairs(mod.selected_submods or {}) do
    selected[id] = true
  end
  picker = {
    mode = "change",
    mod_id = mod.mod_id,
    name = mod.name,
    submods = submods,
    selected = selected,
  }
  den.ui.push(picker_page())
end

function plugin.actions.toggle_installed(mod_id)
  if not current or working then return end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  local mod = current.installed_by_id[mod_id]
  if not mod then return end
  local next_state = not mod.enabled
  local ok, why = den.mods.set_enabled{
    system = current.system,
    title_id = current.title_id,
    mod_id = mod_id,
    enabled = next_state,
  }
  if not ok then
    den.ui.toast(tostring(why))
    return
  end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  local updated = current.installed_by_id[mod_id]
  den.ui.toast(next_state and den.tr("Enabled {}", mod.name) or den.tr("Disabled {}", mod.name))
  if detail and detail.profile.mod_id == mod_id then
    den.ui.set(mod_detail_page())
  elseif updated then
    den.ui.set(installed_mod_page(updated))
  else
    den.ui.set(hub_page())
  end
end

function plugin.actions.uninstall_mod(mod_id)
  if not current or working then return end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  local mod = current.installed_by_id[mod_id]
  if not mod then return end
  local ok, why = den.mods.uninstall{
    system = current.system,
    title_id = current.title_id,
    mod_id = mod_id,
  }
  if not ok then
    if why ~= "cancelled" then den.ui.toast(tostring(why)) end
    return
  end
  current.installed, current.installed_by_id = refresh_installed(current.game, current.title_id)
  den.ui.toast(den.tr("Uninstalled {}", mod.name))
  if detail and detail.profile.mod_id == mod_id then
    den.ui.set(mod_detail_page())
  else
    if den.ui.depth() > hub_depth() then den.ui.pop() end
    den.ui.set(hub_page())
  end
end

return plugin
