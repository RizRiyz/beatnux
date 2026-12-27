-- Talking to the model: one streamed request through curl.
--
-- Two formats, chosen by the address: .../chat/completions is OpenAI's (most
-- services, Ollama, llama.cpp, LM Studio), anything else Anthropic's Messages
-- API.  The conversation is always kept in the Messages format; the OpenAI one
-- is made from it per request and its reply turned back.
--
-- curl gets its headers (with the key) on fd 3, from a pipe: the key is never
-- on a command line or in a file.
local bsys = require "bsys"
local conf = require "conf"
local json_encode, json_decode, null = bsys.json_encode, bsys.json_decode, bsys.null

local M = {}

local function curl_quote(s)
	return '"' .. s:gsub('[\\"]', "\\%0") .. '"'
end

local function headers(cfg)
	local h = { "content-type: application/json", "accept: text/event-stream" }
	if conf.oai(cfg.url) then
		if cfg.key then h[#h + 1] = "authorization: Bearer " .. cfg.key end
	else
		h[#h + 1] = "anthropic-version: 2023-06-01"
		if cfg.key then h[#h + 1] = "x-api-key: " .. cfg.key end
	end
	local out = {}
	for _, v in ipairs(h) do out[#out + 1] = "header = " .. curl_quote(v) end
	return table.concat(out, "\n") .. "\n"
end

-- ---- the OpenAI format, from the Messages one ----

local function result_text(c)
	if type(c) == "string" then return c, {} end
	local t, imgs = {}, {}
	for _, b in ipairs(c or {}) do
		if b.type == "text" then t[#t + 1] = b.text
		elseif b.type == "image" then imgs[#imgs + 1] = b end
	end
	return table.concat(t, "\n"), imgs
end

local function oai_messages(system, messages)
	local out = { { role = "system", content = system } }
	for _, m in ipairs(messages) do
		if m.role == "user" then
			if type(m.content) == "string" then
				out[#out + 1] = { role = "user", content = m.content }
			else
				local texts, imgs = {}, {}
				for _, b in ipairs(m.content) do
					if b.type == "tool_result" then
						local t, im = result_text(b.content)
						out[#out + 1] = { role = "tool", tool_call_id = b.tool_use_id, content = t ~= "" and t or "(done)" }
						for _, i in ipairs(im) do imgs[#imgs + 1] = i end
					elseif b.type == "text" then
						texts[#texts + 1] = b.text
					elseif b.type == "image" then
						imgs[#imgs + 1] = b
					end
				end
				if #imgs > 0 then
					local parts = bsys.array()
					parts[1] = { type = "text", text = #texts > 0 and table.concat(texts, "\n") or "The picture from the tool:" }
					for _, i in ipairs(imgs) do
						parts[#parts + 1] = { type = "image_url", image_url = {
							url = "data:" .. i.source.media_type .. ";base64," .. i.source.data } }
					end
					out[#out + 1] = { role = "user", content = parts }
				elseif #texts > 0 then
					out[#out + 1] = { role = "user", content = table.concat(texts, "\n") }
				end
			end
		else
			local text, calls, think = {}, bsys.array(), nil
			for _, b in ipairs(m.content) do
				if b.type == "text" then text[#text + 1] = b.text
				elseif b.type == "tool_use" then
					calls[#calls + 1] = { id = b.id, type = "function",
						["function"] = { name = b.name, arguments = json_encode(b.input) } }
				elseif b.type == "thinking" and b.oai then think = b.thinking end
			end
			local msg = { role = "assistant", content = #text > 0 and table.concat(text) or null }
			if #calls > 0 then msg.tool_calls = calls end
			if think then msg.reasoning_content = think end
			out[#out + 1] = msg
		end
	end
	return bsys.array(out)
end

local function oai_tools(tools)
	local out = bsys.array()
	for _, t in ipairs(tools) do
		out[#out + 1] = { type = "function", ["function"] = {
			name = t.name, description = t.description, parameters = t.input_schema } }
	end
	return out
end

local function body(cfg, req)
	local tools = {}
	for _, t in ipairs(req.tools or {}) do
		tools[#tools + 1] = { name = t.name, description = t.description, input_schema = t.input_schema }
	end
	if conf.oai(cfg.url) then
		local b = { model = cfg.model, messages = oai_messages(req.system, req.messages), stream = true,
			stream_options = { include_usage = true }, max_tokens = req.max_tokens or cfg.max_tokens,
			reasoning = { enabled = cfg.think } }
		if #tools > 0 then b.tools = oai_tools(tools) end
		return json_encode(b)
	end
	-- only what the Messages API knows: no notes of ours, no thinking without
	-- its signature (from an OpenAI-format service earlier in the chat)
	local msgs = bsys.array()
	for _, m in ipairs(req.messages) do
		if type(m.content) == "string" then
			msgs[#msgs + 1] = m
		else
			local c = bsys.array()
			for _, b in ipairs(m.content) do
				if b.type == "tool_use" then
					c[#c + 1] = { type = "tool_use", id = b.id, name = b.name, input = b.input }
				elseif b.type == "thinking" then
					if b.signature and b.signature ~= "" then
						c[#c + 1] = { type = "thinking", thinking = b.thinking, signature = b.signature }
					end
				else
					c[#c + 1] = b
				end
			end
			if #c == 0 then c[1] = { type = "text", text = "(nothing)" } end
			msgs[#msgs + 1] = { role = m.role, content = c }
		end
	end
	local b = { model = cfg.model, max_tokens = req.max_tokens or cfg.max_tokens, system = req.system,
		messages = msgs, stream = true }
	if #tools > 0 then b.tools = tools end
	if not cfg.think then b.thinking = { type = "disabled" } end
	return json_encode(b)
end

-- ---- the stream ----

-- an error body (or an SSE error event) in words
local function error_words(code, raw)
	local ok, j = pcall(json_decode, raw)
	local msg
	if ok and type(j) == "table" then
		local e = j.error
		if type(e) == "table" then msg = e.message or e.type
		elseif type(e) == "string" then msg = e end
		msg = msg or j.message or j.detail
		if type(msg) ~= "string" then msg = nil end
	end
	msg = msg or raw:gsub("%s+", " "):sub(1, 200)
	if code == 401 or code == 403 then return "the service refused the key (" .. code .. "): " .. msg end
	if code == 404 then return "not found (404): check the address and the model: " .. msg end
	if code == 429 then return "too many requests or out of credit (429): " .. msg end
	if code and code >= 500 then return "the service failed (" .. code .. "): " .. msg end
	return (code and code > 0 and ("HTTP " .. code .. ": ") or "") .. msg
end

local CURL_ERR = {
	[6] = "can't find the service's address (DNS): is Wi-Fi connected?",
	[7] = "can't connect to the service",
	[28] = "the service took too long to answer",
	[35] = "the secure connection failed (TLS)",
	[60] = "the service's certificate isn't valid (is the clock right?)",
	[52] = "the service closed the connection without an answer",
	[56] = "the connection broke",
}

--[[ request(cfg, req, ev, ctl)
  req: {system=, messages=, tools=, max_tokens=}
  ev:  {text=function(delta), think=function(bytes), tool=function(name), status=function(s)}
  ctl: {fds={...}, pump=function(ready), cancelled=function()}
  -> {content=blocks, stop=reason, usage={input=, output=}} or nil, why, stopped ]]
function M.request(cfg, req, ev, ctl)
	local oai = conf.oai(cfg.url)
	local tmp = os.tmpname()
	local f = io.open(tmp, "w")
	if not f then return nil, "can't write " .. tmp end
	local ok, data = pcall(body, cfg, req)
	if not ok then f:close(); os.remove(tmp); return nil, "can't make the request: " .. tostring(data) end
	f:write(data)
	f:close()
	local sent = #data
	data = nil
	local argv = { "curl", "-sS", "-N", "-X", "POST", cfg.url, "-K", "/proc/self/fd/3",
		"--data-binary", "@" .. tmp, "--connect-timeout", "20", "--max-time", "900",
		"-w", "\n@@beats-http %{http_code}\n" }
	local pid, fd = bsys.spawn(argv, { fd3 = headers(cfg) })
	if not pid then os.remove(tmp); return nil, "can't run curl: " .. tostring(fd) end
	if ev.status then ev.status(string.format("asking %s (%.0f KB)", cfg.model, sent / 1024)) end

	local res = { content = bsys.array(), usage = { input = 0, output = 0 } }
	local blocks = {}		-- by index: {type=, text|json|thinking|...}
	local calls = {}		-- OpenAI: tool calls by index
	local oai_text, oai_think
	local buf, raw, code, sse, err = "", {}, nil, false, nil
	local rawn, stopped, think_n = 0, false, 0

	local function block_done(b)
		if not b or b.done then return end
		b.done = true
		if b.type == "tool_use" then
			local okj, input = pcall(json_decode, b.json ~= "" and b.json or "{}")
			if not okj or type(input) ~= "table" then input = {}; b.bad = true end
			res.content[#res.content + 1] = { type = "tool_use", id = b.id, name = b.name, input = input, bad = b.bad }
		elseif b.type == "text" then
			if b.text ~= "" then res.content[#res.content + 1] = { type = "text", text = b.text } end
		elseif b.type == "thinking" then
			res.content[#res.content + 1] = { type = "thinking", thinking = b.text, signature = b.signature }
		elseif b.type == "redacted_thinking" then
			res.content[#res.content + 1] = { type = "redacted_thinking", data = b.data }
		end
	end

	local function on_anthropic(j)
		local t = j.type
		if t == "message_start" and type(j.message) == "table" and type(j.message.usage) == "table" then
			local u = j.message.usage
			res.usage.input = (tonumber(u.input_tokens) or 0) + (tonumber(u.cache_read_input_tokens) or 0)
				+ (tonumber(u.cache_creation_input_tokens) or 0)
		elseif t == "content_block_start" then
			local cb = j.content_block or {}
			local b = { type = cb.type, text = cb.text or cb.thinking or "", json = "", id = cb.id, name = cb.name,
				signature = cb.signature, data = cb.data }
			if b.type == "tool_use" and type(cb.input) == "table" and next(cb.input) then b.json = json_encode(cb.input) end
			blocks[j.index or #blocks] = b
			if b.type == "tool_use" and ev.tool then ev.tool(b.name) end
			if b.type == "text" and b.text ~= "" and ev.text then ev.text(b.text) end
		elseif t == "content_block_delta" then
			local b, d = blocks[j.index or 0], j.delta or {}
			if not b then return end
			if d.type == "text_delta" and d.text then
				b.text = b.text .. d.text
				if ev.text then ev.text(d.text) end
			elseif d.type == "input_json_delta" and d.partial_json then
				b.json = b.json .. d.partial_json
				if ev.status then ev.status(string.format("writing %s  %.1f KB", b.name or "", #b.json / 1024)) end
			elseif d.type == "thinking_delta" and d.thinking then
				b.text = b.text .. d.thinking
				think_n = think_n + #d.thinking
				if ev.think then ev.think(think_n) end
			elseif d.type == "signature_delta" and d.signature then
				b.signature = (b.signature or "") .. d.signature
			end
		elseif t == "content_block_stop" then
			block_done(blocks[j.index or 0])
		elseif t == "message_delta" then
			if type(j.delta) == "table" and j.delta.stop_reason then res.stop = j.delta.stop_reason end
			if type(j.usage) == "table" then res.usage.output = tonumber(j.usage.output_tokens) or res.usage.output end
		elseif t == "error" then
			err = error_words(nil, json_encode(j))
		end
	end

	local function on_openai(j)
		if type(j.error) == "table" or type(j.error) == "string" then
			err = error_words(nil, json_encode(j))
			return
		end
		if type(j.usage) == "table" then
			res.usage.input = tonumber(j.usage.prompt_tokens) or res.usage.input
			res.usage.output = tonumber(j.usage.completion_tokens) or res.usage.output
		end
		local c = type(j.choices) == "table" and j.choices[1]
		if type(c) ~= "table" then return end
		local d = type(c.delta) == "table" and c.delta or (type(c.message) == "table" and c.message) or {}
		if type(d.content) == "string" and d.content ~= "" then
			oai_text = (oai_text or "") .. d.content
			if ev.text then ev.text(d.content) end
		end
		local r = d.reasoning_content or d.reasoning
		if type(r) == "string" and r ~= "" then
			oai_think = (oai_think or "") .. r
			think_n = think_n + #r
			if ev.think then ev.think(think_n) end
		end
		if type(d.tool_calls) == "table" then
			for k, tc in ipairs(d.tool_calls) do
				local i = tonumber(tc.index) or (k - 1)
				local call = calls[i + 1]
				if not call then
					call = { id = "", name = "", args = "" }
					calls[i + 1] = call
				end
				if type(tc.id) == "string" and tc.id ~= "" then call.id = tc.id end
				local fn = tc["function"]
				if type(fn) == "table" then
					if type(fn.name) == "string" and fn.name ~= "" then
						if call.name == "" and ev.tool then ev.tool(fn.name) end
						call.name = call.name .. fn.name
					end
					if type(fn.arguments) == "string" then call.args = call.args .. fn.arguments
					elseif type(fn.arguments) == "table" then call.args = json_encode(fn.arguments) end
					if ev.status then ev.status(string.format("writing %s  %.1f KB", call.name, #call.args / 1024)) end
				end
			end
		end
		if type(c.finish_reason) == "string" then
			local fr = c.finish_reason
			res.stop = fr == "tool_calls" and "tool_use" or fr == "length" and "max_tokens" or "end_turn"
		end
	end

	local function line(l)
		l = l:gsub("\r$", "")
		local hc = l:match("^@@beats%-http (%d+)$")
		if hc then code = tonumber(hc); return end
		local d = l:match("^data:%s?(.*)$")
		if d then
			sse = true
			if d == "[DONE]" or d == "" then return end
			local okj, j = pcall(json_decode, d)
			if okj and type(j) == "table" then
				if oai then on_openai(j) else on_anthropic(j) end
			end
		elseif not l:match("^event:") and not l:match("^:") and l ~= "" and rawn < 16384 then
			raw[#raw + 1] = l
			rawn = rawn + #l
		end
	end

	while true do
		if ctl and ctl.cancelled() then
			bsys.kill(-pid, 15)
			stopped = true
			break
		end
		local fds = { fd }
		for _, x in ipairs(ctl and ctl.fds or {}) do fds[#fds + 1] = x end
		local ready = bsys.poll(fds, 250)
		if ctl and ctl.pump then ctl.pump(ready) end
		if ready[fd] then
			local chunk = bsys.read(fd, 16384)
			if chunk == "" then break end
			if chunk then
				buf = buf .. chunk
				while true do
					local nl = buf:find("\n", 1, true)
					if not nl then break end
					line(buf:sub(1, nl - 1))
					buf = buf:sub(nl + 1)
				end
			end
		end
	end
	if buf ~= "" then line(buf) end
	bsys.close(fd)
	local st = bsys.wait(pid, true)
	os.remove(tmp)
	if stopped then return nil, "stopped", true end

	-- OpenAI: blocks from the pieces
	if oai then
		if oai_think then res.content[#res.content + 1] = { type = "thinking", thinking = oai_think, oai = true } end
		if oai_text and oai_text ~= "" then res.content[#res.content + 1] = { type = "text", text = oai_text } end
		for i, c in ipairs(calls) do
			if c.name ~= "" then
				local okj, input = pcall(json_decode, c.args ~= "" and c.args or "{}")
				local bad = not okj or type(input) ~= "table"
				res.content[#res.content + 1] = { type = "tool_use",
					id = c.id ~= "" and c.id or ("call_" .. bsys.time() .. "_" .. i), name = c.name,
					input = bad and {} or input, bad = bad }
			end
		end
	else
		for _, b in pairs(blocks) do block_done(b) end	-- (a stream cut short)
	end

	if err then return nil, err end
	if code and code ~= 200 then return nil, error_words(code, table.concat(raw, "\n")) end
	if st ~= 0 and not sse then
		return nil, CURL_ERR[st] or ("curl failed (" .. tostring(st) .. ")" ..
			(#raw > 0 and (": " .. table.concat(raw, " "):sub(1, 160)) or ""))
	end
	if not sse then
		-- an answer that wasn't streamed (some servers): one JSON body
		local okj, j = pcall(json_decode, table.concat(raw, "\n"))
		if okj and type(j) == "table" then
			if oai then on_openai(j) else
				for _, b in ipairs(j.content or {}) do res.content[#res.content + 1] = b end
				res.stop = j.stop_reason
			end
			if oai and oai_text then res.content[#res.content + 1] = { type = "text", text = oai_text } end
		else
			return nil, "the service's answer wasn't understood"
		end
	end
	res.stop = res.stop or "end_turn"
	return res
end

return M
