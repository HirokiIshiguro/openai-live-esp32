#include "live.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

enum inference_state {
  INFERENCE_AWAKE,
  INFERENCE_WAITING_FOR_SPEECH,
  INFERENCE_PAUSED,
};

struct live_session {
  /* The session configuration, kept only until the offer is made: with the
   * function definitions its tree is large (openai-live #202). */
  cJSON *config;
  bool responses; // Responses delegation, for live_session_response_item.
  live_send_fn send;
  live_event_fn on_event;
  void *context;
  live_state_t state;
  uint64_t sequence;
  bool busy;
  bool finalized;
  enum inference_state inference;
  char id[128];
};

static bool text_fits(const char *text, size_t maximum) {
  return text && text[0] && strlen(text) <= maximum;
}

static bool eagerness_valid(const char *text) {
  return !strcmp(text, "low") || !strcmp(text, "medium") ||
         !strcmp(text, "high");
}

/* Reject ambiguous discriminators and IDs instead of selecting the first. */
static const cJSON *field(const cJSON *object, const char *name) {
  if (!cJSON_IsObject(object))
    return NULL;
  const cJSON *found = NULL;
  const cJSON *child = NULL;
  cJSON_ArrayForEach(child, object) {
    if (strcmp(child->string, name) == 0) {
      if (found)
        return NULL;
      found = child;
    }
  }
  return found;
}

static const char *string_field(const cJSON *object, const char *name) {
  const cJSON *value = field(object, name);
  return cJSON_IsString(value) ? value->valuestring : NULL;
}

/* Checks the whole text before cJSON allocates a tree or descends into it:
 * the size, 32 nesting levels, raw and decoded NULs, and balanced brackets
 * and quotes. live_session_receive() runs it on the event as received, so the
 * "tools" values that live_json_without_tools() drops are checked too. */
static live_result_t check_json(const char *json, size_t length) {
  if (!json || !length)
    return LIVE_INVALID_ARGUMENT;
  if (length > LIVE_MAX_JSON_BYTES)
    return LIVE_LIMIT_EXCEEDED;
  unsigned depth = 0;
  bool quoted = false, escaped = false;
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)json[i];
    if (!c)
      return LIVE_INVALID_JSON;
    if (quoted) {
      if (c < 0x20)
        return LIVE_INVALID_JSON;
      if (escaped)
        escaped = false;
      else if (c == '\\') {
        /* cJSON strings are NUL-terminated: reject decoded NULs so
         * an event discriminator or session ID cannot be truncated. */
        if (length - i >= 6 && !memcmp(json + i, "\\u0000", 6))
          return LIVE_INVALID_JSON;
        escaped = true;
      } else if (c == '"')
        quoted = false;
    } else if (c == '"')
      quoted = true;
    else if (c == '{' || c == '[') {
      if (++depth > 32)
        return LIVE_LIMIT_EXCEEDED;
    } else if (c == '}' || c == ']') {
      if (!depth)
        return LIVE_INVALID_JSON;
      --depth;
    }
  }
  if (depth || quoted)
    return LIVE_INVALID_JSON;
  return LIVE_OK;
}

static live_result_t parse_value(const char *json, size_t length, cJSON **out) {
  *out = NULL;
  live_result_t checked = check_json(json, length);
  if (checked != LIVE_OK)
    return checked;
  const char *end = NULL;
  cJSON *root = cJSON_ParseWithLengthOpts(json, length, &end, false);
  if (!root)
    return LIVE_INVALID_JSON;
  while (end < json + length && isspace((unsigned char)*end))
    ++end;
  if (end != json + length) {
    cJSON_Delete(root);
    return LIVE_INVALID_JSON;
  }
  *out = root;
  return LIVE_OK;
}

/* Index after the string that starts at json[i], or 0 if it does not end. */
static size_t skip_string(const char *json, size_t length, size_t i) {
  for (++i; i < length; ++i) {
    if (json[i] == '\\')
      ++i;
    else if (json[i] == '"')
      return i + 1;
  }
  return 0;
}

static size_t skip_space(const char *json, size_t length, size_t i) {
  while (i < length && (json[i] == ' ' || json[i] == '\t' || json[i] == '\n' ||
                        json[i] == '\r'))
    ++i;
  return i;
}

/* Index after the array or object that starts at json[i], or 0 when it does
 * not end, its brackets do not match, or it nests deeper than 64 levels. */
static size_t skip_container(const char *json, size_t length, size_t i) {
  uint64_t arrays = 0; // One bit a level: 1 for an array, 0 for an object.
  unsigned depth = 0;
  while (i < length) {
    char c = json[i];
    if (c == '"') {
      i = skip_string(json, length, i);
      if (!i)
        return 0;
      continue;
    }
    if (c == '[' || c == '{') {
      if (depth == 64)
        return 0;
      arrays = (arrays << 1) | (uint64_t)(c == '[');
      ++depth;
    } else if (c == ']' || c == '}') {
      if (!depth || (int)(arrays & 1) != (c == ']'))
        return 0;
      arrays >>= 1;
      if (!--depth)
        return i + 1;
    }
    ++i;
  }
  return 0;
}

/* Writes json without the "tools" containers into out (when not NULL) and
 * returns the length, or 0 when json is not balanced. *dropped counts the
 * bytes left out. A string followed by ':' is a key; strings are skipped
 * whole, so "tools" inside text is never taken for a key. */
static size_t strip_tools(const char *json, size_t length, char *out,
                          size_t *dropped) {
  static const char key[] = "\"tools\"";
  size_t written = 0, copied = 0, i = 0;
  *dropped = 0;
  while (i < length) {
    if (json[i] != '"') {
      ++i;
      continue;
    }
    size_t end = skip_string(json, length, i);
    if (!end)
      return 0;
    size_t colon = skip_space(json, length, end);
    if (end - i == sizeof(key) - 1 && !memcmp(json + i, key, end - i) &&
        colon < length && json[colon] == ':') {
      size_t value = skip_space(json, length, colon + 1);
      if (value < length && (json[value] == '[' || json[value] == '{')) {
        size_t after = skip_container(json, length, value);
        if (!after)
          return 0;
        if (out) {
          memcpy(out + written, json + copied, value + 1 - copied);
          out[written + value + 1 - copied] = json[value] == '[' ? ']' : '}';
        }
        written += value + 2 - copied;
        *dropped += after - value - 2;
        copied = i = after;
        continue;
      }
    }
    i = end;
  }
  if (out)
    memcpy(out + written, json + copied, length - copied);
  return written + length - copied;
}

char *live_json_without_tools(const char *json, size_t length,
                              size_t *out_length) {
  size_t dropped = 0;
  if (!json || !out_length)
    return NULL;
  *out_length = 0;
  // Keep rejecting NUL bytes even where the tools would be dropped.
  if (memchr(json, 0, length))
    return NULL;
  size_t size = strip_tools(json, length, NULL, &dropped);
  if (!size || !dropped)
    return NULL;
  char *copy = malloc(size + 1);
  if (!copy)
    return NULL;
  strip_tools(json, length, copy, &dropped);
  copy[size] = 0;
  *out_length = size;
  return copy;
}

static live_result_t parse(const char *json, size_t length, cJSON **out) {
  live_result_t result = parse_value(json, length, out);
  if (result == LIVE_OK && !cJSON_IsObject(*out)) {
    cJSON_Delete(*out);
    *out = NULL;
    return LIVE_INVALID_JSON;
  }
  return result;
}

static bool function_tools_valid(const cJSON *tools) {
  if (!cJSON_IsArray(tools) || cJSON_GetArraySize(tools) < 1 ||
      cJSON_GetArraySize(tools) > LIVE_MAX_FUNCTION_TOOLS)
    return false;
  const cJSON *tool;
  cJSON_ArrayForEach(tool, tools) {
    const char *type = string_field(tool, "type");
    const char *name = string_field(tool, "name");
    if (!type || strcmp(type, "function") || !text_fits(name, 64) ||
        !cJSON_IsObject(field(tool, "parameters")))
      return false;
    for (const cJSON *prior = tools->child; prior != tool; prior = prior->next)
      if (!strcmp(name, string_field(prior, "name")))
        return false;
  }
  return true;
}

/* Session input is shared with delegated Responses calls. Seed one stable
 * developer message before any conversational history. */
static bool add_developer_message(cJSON *session, const char *text) {
  cJSON *input = cJSON_AddArrayToObject(session, "input");
  cJSON *message = input ? cJSON_CreateObject() : NULL;
  if (!message || !cJSON_AddItemToArray(input, message)) {
    cJSON_Delete(message);
    return false;
  }
  cJSON *content = cJSON_AddArrayToObject(message, "content");
  cJSON *part = content ? cJSON_CreateObject() : NULL;
  if (!part || !cJSON_AddItemToArray(content, part)) {
    cJSON_Delete(part);
    return false;
  }
  return cJSON_AddStringToObject(message, "type", "message") &&
         cJSON_AddStringToObject(message, "role", "developer") &&
         cJSON_AddStringToObject(part, "type", "input_text") &&
         cJSON_AddStringToObject(part, "text", text);
}

static live_result_t copy_json(cJSON *root, char *out, size_t capacity) {
  /* Straight into out: printing first takes two more copies of the text from
   * the heap. cJSON wants a few bytes to spare, so near the limits the text is
   * printed and measured as before. */
  size_t room = capacity < LIVE_MAX_JSON_BYTES ? capacity : LIVE_MAX_JSON_BYTES;
  if (cJSON_PrintPreallocated(root, out, (int)room, false))
    return LIVE_OK;
  char *encoded = cJSON_PrintUnformatted(root);
  if (!encoded)
    return LIVE_OUT_OF_MEMORY;
  size_t size = strlen(encoded) + 1;
  live_result_t result = size > LIVE_MAX_JSON_BYTES ? LIVE_LIMIT_EXCEEDED
                         : size > capacity          ? LIVE_BUFFER_TOO_SMALL
                                                    : LIVE_OK;
  if (result == LIVE_OK)
    memcpy(out, encoded, size);
  cJSON_free(encoded);
  return result;
}

live_result_t live_session_create(const live_config_t *config,
                                  live_session_t **out) {
  if (!out)
    return LIVE_INVALID_ARGUMENT;
  *out = NULL;
  if (!config || !config->send ||
      (config->model && !text_fits(config->model, 127)) ||
      (config->instructions && strlen(config->instructions) > 4096) ||
      (config->voice && !text_fits(config->voice, 63)) ||
      (config->speech_eagerness &&
       !eagerness_valid(config->speech_eagerness)) ||
      (config->responses_model && !text_fits(config->responses_model, 127)) ||
      (config->responses_service_tier &&
       !text_fits(config->responses_service_tier, 31)) ||
      (config->responses_instructions &&
       strlen(config->responses_instructions) > 4096) ||
      (config->responses_tools_json &&
       !text_fits(config->responses_tools_json,
                  LIVE_MAX_FUNCTION_TOOLS_BYTES)) ||
      (config->idle_timeout_s &&
       (!config->wake_on_speech ||
        config->idle_timeout_s < LIVE_MIN_IDLE_TIMEOUT_S ||
        config->idle_timeout_s > LIVE_MAX_IDLE_TIMEOUT_S)) ||
      (!config->responses_model &&
       (config->responses_service_tier || config->responses_instructions ||
        config->responses_web_search || config->responses_tools_json)))
    return LIVE_INVALID_ARGUMENT;
  if (config->responses_tools_json) {
    cJSON *tools = NULL;
    live_result_t result =
        parse_value(config->responses_tools_json,
                    strlen(config->responses_tools_json), &tools);
    bool valid = result == LIVE_OK && function_tools_valid(tools);
    cJSON_Delete(tools);
    if (!valid)
      return LIVE_INVALID_ARGUMENT;
  }
  live_session_t *s = calloc(1, sizeof(*s));
  if (!s)
    return LIVE_OUT_OF_MEMORY;
  s->send = config->send;
  s->on_event = config->on_event;
  s->context = config->context;
  s->inference = config->wake_on_speech ? INFERENCE_WAITING_FOR_SPEECH
                                        : INFERENCE_AWAKE;
  s->config = cJSON_CreateObject();
  if (!s->config || !cJSON_AddStringToObject(
                        s->config, "model",
                        config->model ? config->model : LIVE_DEFAULT_MODEL))
    goto oom;
  if (config->instructions &&
      !cJSON_AddStringToObject(s->config, "instructions", config->instructions))
    goto oom;
  if (config->voice) {
    cJSON *audio = cJSON_AddObjectToObject(s->config, "audio");
    cJSON *output = audio ? cJSON_AddObjectToObject(audio, "output") : NULL;
    if (!output || !cJSON_AddStringToObject(output, "voice", config->voice))
      goto oom;
  }
  if (config->speech_eagerness &&
      !cJSON_AddStringToObject(s->config, "speech_eagerness",
                               config->speech_eagerness))
    goto oom;
  if (config->wake_on_speech) {
    cJSON *wake = cJSON_AddObjectToObject(s->config, "wake_policy");
    if (!wake || !cJSON_AddStringToObject(wake, "type", "speech") ||
        (config->idle_timeout_s &&
         !cJSON_AddNumberToObject(s->config, "idle_timeout_s",
                                  config->idle_timeout_s)))
      goto oom;
  }
  cJSON *delegation = cJSON_AddObjectToObject(s->config, "delegation");
  if (!delegation ||
      !cJSON_AddStringToObject(
          delegation, "type", config->responses_model ? "responses" : "client"))
    goto oom;
  if (config->responses_model) {
    cJSON *responses = cJSON_AddObjectToObject(delegation, "responses");
    if (!responses ||
        !cJSON_AddStringToObject(responses, "model", config->responses_model))
      goto oom;
    if (config->responses_service_tier &&
        !cJSON_AddStringToObject(responses, "service_tier",
                                 config->responses_service_tier))
      goto oom;
    if (config->responses_instructions) {
      const char *instructions = config->responses_instructions;
      const char prefix[] = "gpt-6.2-"; // Includes dated snapshots.
      if (!strncmp(config->responses_model, prefix, sizeof(prefix) - 1)) {
        if (*instructions && !add_developer_message(s->config, instructions))
          goto oom;
      } else if (!cJSON_AddStringToObject(responses, "instructions",
                                          instructions)) {
        goto oom;
      }
    }
    if (config->responses_web_search || config->responses_tools_json) {
      cJSON *tools = NULL;
      if (config->responses_tools_json)
        parse_value(config->responses_tools_json,
                    strlen(config->responses_tools_json), &tools);
      else
        tools = cJSON_CreateArray();
      if (!tools || !cJSON_AddItemToObject(responses, "tools", tools)) {
        cJSON_Delete(tools);
        goto oom;
      }
      if (!cJSON_AddStringToObject(responses, "tool_choice", "auto") ||
          (config->responses_tools_json &&
           !cJSON_AddBoolToObject(responses, "parallel_tool_calls", false)))
        goto oom;
      if (config->responses_web_search) {
        cJSON *search = cJSON_CreateObject();
        if (!search)
          goto oom;
        if (!cJSON_AddItemToArray(tools, search)) {
          cJSON_Delete(search);
          goto oom;
        }
        if (!cJSON_AddStringToObject(search, "type", "web_search"))
          goto oom;
      }
    }
  }
  s->responses = config->responses_model != NULL;
  *out = s;
  return LIVE_OK;
oom:
  cJSON_Delete(s->config);
  free(s);
  return LIVE_OUT_OF_MEMORY;
}

live_result_t live_session_destroy(live_session_t *s) {
  if (!s)
    return LIVE_OK;
  if (s->busy)
    return LIVE_BUSY;
  cJSON_Delete(s->config);
  free(s);
  return LIVE_OK;
}

live_state_t live_session_state(const live_session_t *s) {
  return s ? s->state : LIVE_CLOSED;
}
const char *live_session_id(const live_session_t *s) { return s ? s->id : ""; }
bool live_session_finalized(const live_session_t *s) {
  return s && s->finalized;
}

live_result_t live_session_offer(live_session_t *s, const char *sdp, char *out,
                                 size_t capacity) {
  if (!s || !out || !capacity || !text_fits(sdp, LIVE_MAX_SDP_BYTES))
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_NEW)
    return LIVE_INVALID_STATE;
  // The configuration is lent to the request, not copied, and taken back.
  cJSON *root = cJSON_CreateObject();
  if (!root || !cJSON_AddItemToObject(root, "session", s->config)) {
    cJSON_Delete(root);
    return LIVE_OUT_OF_MEMORY;
  }
  cJSON *transport = cJSON_AddObjectToObject(root, "transport");
  live_result_t result = LIVE_OUT_OF_MEMORY;
  if (transport && cJSON_AddStringToObject(transport, "type", "webrtc") &&
      cJSON_AddStringToObject(transport, "sdp", sdp))
    result = copy_json(root, out, capacity);
  cJSON_DetachItemFromObjectCaseSensitive(root, "session");
  cJSON_Delete(root);
  if (result == LIVE_OK) {
    // A session makes one offer; nothing reads the configuration after it.
    cJSON_Delete(s->config);
    s->config = NULL;
    s->state = LIVE_SIGNALING;
  }
  return result;
}

static live_result_t parse_answer(live_session_t *s, int status,
                                  const char *json, size_t length,
                                  char *sdp_out, size_t capacity,
                                  live_connection_t *ticket) {
  if (!s || !sdp_out || !capacity)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_SIGNALING)
    return LIVE_INVALID_STATE;
  if (status != 201)
    return LIVE_HTTP_ERROR;
  cJSON *root = NULL;
  live_result_t result = parse(json, length, &root);
  if (result != LIVE_OK)
    return result;
  const char *id = string_field(ticket ? root : field(root, "session"), "id");
  const cJSON *expiry = field(root, "expires_at");
  const cJSON *transport = field(root, "transport");
  const char *kind = string_field(transport, "type");
  const char *sdp = string_field(transport, "sdp");
  if (!text_fits(id, (ticket ? sizeof(ticket->id) : sizeof(s->id)) - 1) ||
      (ticket &&
       (strspn(id, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456"
                   "789-_") != strlen(id) ||
        !cJSON_IsNumber(expiry) ||
        !(expiry->valuedouble >= 1 && expiry->valuedouble <= 253402300799.0) ||
        (int64_t)expiry->valuedouble != expiry->valuedouble)) ||
      !kind || strcmp(kind, "webrtc") || !text_fits(sdp, LIVE_MAX_SDP_BYTES))
    result = LIVE_INVALID_JSON;
  else if (strlen(sdp) + 1 > capacity)
    result = LIVE_BUFFER_TOO_SMALL;
  else {
    strcpy(sdp_out, sdp);
    if (ticket) {
      strcpy(ticket->id, id);
      ticket->expires_at = (int64_t)expiry->valuedouble;
    } else
      strcpy(s->id, id);
    s->state = LIVE_WAITING;
  }
  cJSON_Delete(root);
  return result;
}

live_result_t live_session_answer(live_session_t *s, int status,
                                  const char *json, size_t length,
                                  char *sdp_out, size_t capacity) {
  return parse_answer(s, status, json, length, sdp_out, capacity, NULL);
}

live_result_t live_connection_answer(live_session_t *s, int status,
                                     const char *json, size_t length,
                                     char *sdp_out, size_t capacity,
                                     live_connection_t *ticket) {
  if (!ticket)
    return LIVE_INVALID_ARGUMENT;
  return parse_answer(s, status, json, length, sdp_out, capacity, ticket);
}

bool live_session_in_standby(const live_session_t *s) {
  return s && s->state == LIVE_ACTIVE && s->inference != INFERENCE_AWAKE;
}

live_result_t live_session_receive(live_session_t *s, const char *json,
                                   size_t length) {
  if (!s)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_WAITING && s->state != LIVE_ACTIVE &&
      s->state != LIVE_CLOSING)
    return LIVE_INVALID_STATE;
  cJSON *root = NULL;
  // The limits apply to the event as received, before the tools are dropped:
  // the size, the nesting and the NULs inside "tools" count too.
  live_result_t checked = check_json(json, length);
  if (checked != LIVE_OK)
    return checked;
  size_t stripped_length = 0;
  char *stripped = live_json_without_tools(json, length, &stripped_length);
  live_result_t result = stripped ? parse(stripped, stripped_length, &root)
                                  : parse(json, length, &root);
  free(stripped);
  if (result != LIVE_OK)
    return result;
  const char *type = string_field(root, "type");
  if (!text_fits(type, 127)) {
    result = LIVE_INVALID_JSON;
    goto done;
  }
  if (!strcmp(type, "session.started") || !strcmp(type, "session.closed")) {
    const char *id = string_field(field(root, "session"), "id");
    if (!text_fits(id, sizeof(s->id) - 1) || (s->id[0] && strcmp(id, s->id))) {
      result = LIVE_INVALID_JSON;
      goto done;
    }
    if (!strcmp(type, "session.started")) {
      if (s->state == LIVE_CLOSING) {
        result = LIVE_INVALID_STATE;
        goto done;
      }
      if (!s->id[0])
        strcpy(s->id, id);
      s->state = LIVE_ACTIVE;
    } else {
      if (!text_fits(string_field(root, "reason"), 127)) {
        result = LIVE_INVALID_JSON;
        goto done;
      }
      if (!s->id[0])
        strcpy(s->id, id);
      s->state = LIVE_CLOSED;
      s->finalized = true;
    }
  }
  if (!strcmp(type, "session.paused") || !strcmp(type, "session.resumed")) {
    // Wake events belong to this session's authenticated data channel. They
    // carry an event ID, with no session resource.
    if (!text_fits(string_field(root, "event_id"), 127)) {
      result = LIVE_INVALID_JSON;
      goto done;
    }
    s->inference = !strcmp(type, "session.paused") ? INFERENCE_PAUSED
                                                   : INFERENCE_AWAKE;
  } else if (s->inference == INFERENCE_WAITING_FOR_SPEECH &&
             (!strcmp(type, "session.input_transcript.delta") ||
              !strcmp(type, "session.output_transcript.delta"))) {
    // An opening turn can occur before the server's first pause/resume cycle.
    const char *delta = string_field(root, "delta");
    if (delta && *delta)
      s->inference = INFERENCE_AWAKE;
  }
  if (s->on_event) {
    s->busy = true;
    s->on_event(s->context, type, json, length);
    s->busy = false;
  }
done:
  cJSON_Delete(root);
  return result;
}

static live_result_t send_command(live_session_t *s, const char *type) {
  if (!s)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_ACTIVE)
    return LIVE_INVALID_STATE;
  char json[192];
  int count = snprintf(json, sizeof(json),
                       "{\"type\":\"%s\",\"event_id\":\"sdk_%" PRIu64 "\"}",
                       type, ++s->sequence);
  if (count < 0 || (size_t)count >= sizeof(json))
    return LIVE_LIMIT_EXCEEDED;
  s->busy = true;
  int status = s->send(s->context, json, (size_t)count);
  s->busy = false;
  return status == 0 ? LIVE_OK : LIVE_SEND_ERROR;
}

live_result_t live_session_mute(live_session_t *s, bool muted) {
  return send_command(s, muted ? "session.input_audio.mute"
                               : "session.input_audio.unmute");
}

live_result_t live_session_commentary(live_session_t *s, const char *text) {
  if (!s || !text || !*text)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_ACTIVE || s->inference != INFERENCE_AWAKE)
    return LIVE_INVALID_STATE;
  if (strlen(text) > LIVE_MAX_COMMENTARY_BYTES)
    return LIVE_LIMIT_EXCEEDED;
  char id[32];
  snprintf(id, sizeof(id), "sdk_%" PRIu64, ++s->sequence);
  cJSON *root = cJSON_CreateObject();
  if (!root ||
      !cJSON_AddStringToObject(root, "type", "session.commentary.append") ||
      !cJSON_AddStringToObject(root, "event_id", id) ||
      !cJSON_AddNullToObject(root, "delegation_id") ||
      !cJSON_AddStringToObject(root, "content", text)) {
    cJSON_Delete(root);
    return LIVE_OUT_OF_MEMORY;
  }
  char *wire = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!wire)
    return LIVE_OUT_OF_MEMORY;
  s->busy = true;
  const int status = s->send(s->context, wire, strlen(wire));
  s->busy = false;
  cJSON_free(wire);
  return status == 0 ? LIVE_OK : LIVE_SEND_ERROR;
}

static bool responses_enabled(const live_session_t *s) {
  return s && s->responses;
}

live_result_t live_session_response_item(live_session_t *s, const char *json,
                                         size_t length) {
  if (!s)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  if (s->state != LIVE_ACTIVE || !responses_enabled(s))
    return LIVE_INVALID_STATE;
  cJSON *item = NULL;
  live_result_t result = parse(json, length, &item);
  if (result != LIVE_OK)
    return result;
  if (!text_fits(string_field(item, "type"), 127)) {
    cJSON_Delete(item);
    return LIVE_INVALID_JSON;
  }
  cJSON_Delete(item);
  // Preserve the validated item instead of creating another copy of a large
  // base64 image in cJSON's serializer. The incoming JSON bound is unchanged.
  char prefix[128];
  int n =
      snprintf(prefix, sizeof(prefix),
               "{\"type\":\"response.item.create\",\"event_id\":\"sdk_%" PRIu64
               "\",\"item\":",
               ++s->sequence);
  if (n < 0 || (size_t)n >= sizeof(prefix) ||
      length + (size_t)n + 2 > LIVE_MAX_JSON_BYTES)
    return LIVE_LIMIT_EXCEEDED;
  size_t bytes = (size_t)n + length + 1;
  char *wire = malloc(bytes + 1);
  if (!wire)
    return LIVE_OUT_OF_MEMORY;
  memcpy(wire, prefix, (size_t)n);
  memcpy(wire + n, json, length);
  wire[bytes - 1] = '}';
  wire[bytes] = 0;
  s->busy = true;
  result = s->send(s->context, wire, bytes) == 0 ? LIVE_OK : LIVE_SEND_ERROR;
  s->busy = false;
  free(wire);
  return result;
}

live_result_t live_session_response_create(live_session_t *s) {
  if (!s)
    return LIVE_INVALID_ARGUMENT;
  if (!responses_enabled(s))
    return LIVE_INVALID_STATE;
  return send_command(s, "response.create");
}

live_result_t live_session_close(live_session_t *s) {
  live_result_t result = send_command(s, "session.close");
  if (result == LIVE_OK)
    s->state = LIVE_CLOSING;
  return result;
}

live_result_t live_session_transport_closed(live_session_t *s) {
  if (!s)
    return LIVE_INVALID_ARGUMENT;
  if (s->busy)
    return LIVE_BUSY;
  s->state = LIVE_CLOSED;
  return LIVE_OK;
}
