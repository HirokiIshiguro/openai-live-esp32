#include "test_live.h"
#include "cJSON.h"
#include "live.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Synthetic fixtures follow the public Live API event contract. They never call
 * a live service. IDs intentionally have no live_ prefix; the protocol treats
 * them as opaque.
 */
static const char answer[] =
    "{\"session\":{\"id\":\"opaque-42\"},"
    "\"transport\":{\"type\":\"webrtc\",\"sdp\":\"v=0\\r\\nanswer\\r\\n\"}}";
static const char started[] = "{\"type\":\"session.started\",\"session\":{"
                              "\"id\":\"opaque-42\",\"status\":\"active\"}}";
static const char closed[] =
    "{\"type\":\"session.closed\",\"reason\":\"close_requested\","
    "\"session\":{\"id\":\"opaque-42\",\"status\":\"active\"},\"usage\":{"
    "\"seconds\":12.4}}";
static const char offer_sdp[] = "v=0\r\ns=quoted \"offer\"\\test\r\n";

typedef struct {
  live_session_t *session;
  int sends;
  int events;
  int send_status;
  bool check_reentry;
  live_result_t reentry;
  live_result_t destroy_reentry;
  char sent[2048];
  char event[512];
  char type[128];
} fixture_t;

/* Keep large work buffers off the microcontroller task stack. Tests serialize.
 */
static char buffer[LIVE_MAX_JSON_BYTES + 1];
static char sdp_buffer[LIVE_MAX_SDP_BYTES + 1];

#define CHECK(condition)                                                       \
  do {                                                                         \
    if (!(condition)) {                                                        \
      printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);              \
      failed = 1;                                                              \
      goto cleanup;                                                            \
    }                                                                          \
  } while (0)

static int send_message(void *context, const char *json, size_t length) {
  fixture_t *f = context;
  ++f->sends;
  if (length >= sizeof(f->sent))
    return -1;
  memcpy(f->sent, json, length);
  f->sent[length] = 0;
  if (f->check_reentry) {
    f->reentry = live_session_close(f->session);
    f->destroy_reentry = live_session_destroy(f->session);
  }
  return f->send_status;
}

static void on_event(void *context, const char *type, const char *json,
                     size_t length) {
  fixture_t *f = context;
  ++f->events;
  snprintf(f->type, sizeof(f->type), "%s", type);
  size_t count = length < sizeof(f->event) - 1 ? length : sizeof(f->event) - 1;
  memcpy(f->event, json, count);
  f->event[count] = 0;
  if (f->check_reentry) {
    f->reentry = live_session_transport_closed(f->session);
    f->destroy_reentry = live_session_destroy(f->session);
  }
}

static live_result_t create(fixture_t *f) {
  live_config_t config = {.model = "fixture-model",
                          .send = send_message,
                          .on_event = on_event,
                          .context = f};
  return live_session_create(&config, &f->session);
}

static live_result_t receive(fixture_t *f, const char *json) {
  return live_session_receive(f->session, json, strlen(json));
}

static int make_waiting(fixture_t *f) {
  return create(f) != LIVE_OK ||
         live_session_offer(f->session, offer_sdp, buffer, sizeof(buffer)) !=
             LIVE_OK ||
         live_session_answer(f->session, 201, answer, strlen(answer),
                             sdp_buffer, sizeof(sdp_buffer)) != LIVE_OK;
}

static const cJSON *get(const cJSON *object, const char *key) {
  return cJSON_GetObjectItemCaseSensitive(object, key);
}

static bool equals(const cJSON *object, const char *key, const char *expected) {
  const cJSON *value = get(object, key);
  return cJSON_IsString(value) && !strcmp(value->valuestring, expected);
}

static int test_configuration_and_offer(void) {
  int failed = 0;
  fixture_t f = {0};
  cJSON *root = NULL;
  char model[] = "fixture-model";
  live_config_t config = {.model = model,
                          .instructions = "A \"quote\"\nline",
                          .voice = "marin",
                          .responses_model = "gpt-6-luna",
                          .send = send_message,
                          .context = &f,
                          .responses_service_tier = "priority",
                          .responses_instructions =
                              "Use web search for current facts.",
                          .responses_web_search = true};
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  model[0] = 'X'; // Configuration is copied, not borrowed.
  CHECK(live_session_offer(f.session, offer_sdp, buffer, 2) ==
        LIVE_BUFFER_TOO_SMALL);
  CHECK(live_session_state(f.session) == LIVE_NEW);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  root = cJSON_Parse(buffer);
  CHECK(root && cJSON_GetArraySize(root) == 2);
  const cJSON *session = get(root, "session");
  CHECK(equals(session, "model", "fixture-model"));
  CHECK(equals(session, "instructions", config.instructions));
  CHECK(equals(get(get(session, "audio"), "output"), "voice", "marin"));
  CHECK(equals(get(session, "delegation"), "type", "responses"));
  const cJSON *responses = get(get(session, "delegation"), "responses");
  CHECK(equals(responses, "model", "gpt-6-luna"));
  CHECK(equals(responses, "service_tier", "priority"));
  CHECK(equals(responses, "instructions", config.responses_instructions));
  CHECK(equals(responses, "tool_choice", "auto"));
  CHECK(cJSON_IsArray(get(responses, "tools")));
  CHECK(cJSON_GetArraySize(get(responses, "tools")) == 1);
  CHECK(equals(cJSON_GetArrayItem(get(responses, "tools"), 0), "type",
               "web_search"));
  CHECK(get(session, "service_tier") == NULL && get(session, "tools") == NULL);
  CHECK(equals(get(root, "transport"), "type", "webrtc"));
  CHECK(equals(get(root, "transport"), "sdp", offer_sdp));
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_INVALID_STATE);
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static int test_invalid_configuration(void) {
  int failed = 0;
  fixture_t f = {0};
  live_config_t config = {.model = "", .send = send_message};
  CHECK(live_session_create(NULL, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(f.session == NULL);
  config.model = "fixture-model";
  config.send = NULL;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.send = send_message;
  memset(buffer, 'a', 128);
  buffer[128] = 0;
  config.model = buffer;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.model = "fixture-model";
  config.responses_web_search = true;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.responses_web_search = false;
  config.responses_service_tier = "priority";
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.responses_model = "gpt-6-luna";
  config.responses_service_tier = "";
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.responses_service_tier = buffer;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.responses_service_tier = NULL;
  memset(buffer, 'a', 4097);
  buffer[4097] = 0;
  config.responses_instructions = buffer;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(live_session_destroy(NULL) == LIVE_OK);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_speech_eagerness(void) {
  int failed = 0;
  fixture_t f = {0};
  cJSON *root = NULL;
  live_config_t config = {.model = "fixture-model", .send = send_message};
  static const char *const values[] = {"low", "medium", "high"};
  for (size_t i = 0; i < 3; ++i) {
    char value[8];
    strcpy(value, values[i]);
    config.speech_eagerness = value;
    CHECK(live_session_create(&config, &f.session) == LIVE_OK);
    value[0] = 'X'; // Copied, not borrowed.
    CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
          LIVE_OK);
    root = cJSON_Parse(buffer);
    CHECK(equals(get(root, "session"), "speech_eagerness", values[i]));
    cJSON_Delete(root);
    root = NULL;
    live_session_destroy(f.session);
    f.session = NULL;
  }
  static const char *const wrong[] = {"", "Low", "auto", "highest", "low "};
  for (size_t i = 0; i < sizeof(wrong) / sizeof(*wrong); ++i) {
    config.speech_eagerness = wrong[i];
    CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
    CHECK(f.session == NULL);
  }
  // Neither a voice nor an eagerness: the request is as it was before them.
  config.speech_eagerness = NULL;
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, "v=0", buffer, sizeof(buffer)) ==
        LIVE_OK);
  CHECK(!strcmp(buffer,
                "{\"session\":{\"model\":\"fixture-model\",\"delegation\":"
                "{\"type\":\"client\"}},\"transport\":{\"type\":\"webrtc\","
                "\"sdp\":\"v=0\"}}"));
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static int test_responses_defaults(void) {
  int failed = 0;
  fixture_t f = {0};
  cJSON *root = NULL;
  live_config_t config = {.model = "fixture-model",
                          .responses_model = "fixture-responses",
                          .send = send_message};
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  root = cJSON_Parse(buffer);
  CHECK(root);
  const cJSON *responses =
      get(get(get(root, "session"), "delegation"), "responses");
  CHECK(equals(responses, "model", "fixture-responses"));
  CHECK(get(responses, "service_tier") == NULL);
  CHECK(get(responses, "instructions") == NULL);
  CHECK(get(responses, "tools") == NULL);
  CHECK(get(responses, "tool_choice") == NULL);
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

/* cJSON's allocations, to see how large a tree grows. */
static size_t heap_now, heap_peak;
static void *counting_malloc(size_t size) {
  size_t *block = malloc(sizeof(size_t) + size);
  if (!block)
    return NULL;
  *block = size;
  heap_now += size;
  if (heap_now > heap_peak)
    heap_peak = heap_now;
  return block + 1;
}
static void counting_free(void *pointer) {
  if (!pointer)
    return;
  size_t *block = (size_t *)pointer - 1;
  heap_now -= *block;
  free(block);
}

/* Writes count function tools; the last description is padded so that the
 * array has total bytes (no padding when total is 0). Returns the length. */
static size_t make_tools(char *out, size_t capacity, int count, size_t total,
                         bool duplicate) {
  size_t length = 0;
  out[length++] = '[';
  for (int i = 0; i < count; ++i) {
    int n = snprintf(out + length, capacity - length,
                     "%s{\"type\":\"function\",\"name\":\"tool_%02d\","
                     "\"description\":\"",
                     i ? "," : "", duplicate && i ? 0 : i);
    if (n < 0 || (size_t)n >= capacity - length)
      return 0;
    length += (size_t)n;
    const char tail[] = "\",\"parameters\":{\"type\":\"object\"}}";
    if (i == count - 1 && total) {
      size_t needed = length + strlen(tail) + 1;
      if (total < needed || total >= capacity)
        return 0;
      memset(out + length, 'd', total - needed);
      length += total - needed;
    }
    if (length + strlen(tail) + 2 > capacity)
      return 0;
    memcpy(out + length, tail, strlen(tail));
    length += strlen(tail);
  }
  out[length++] = ']';
  out[length] = 0;
  return length;
}

/* The offer is the same text whether it is printed straight into the buffer or,
 * without the bytes that cJSON wants to spare, printed first and copied. */
static int test_offer_room(void) {
  static char expected[LIVE_MAX_JSON_BYTES + 1];
  int failed = 0;
  fixture_t f = {0};
  CHECK(create(&f) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  size_t size = strlen(buffer) + 1;
  memcpy(expected, buffer, size);
  for (size_t spare = 0; spare < 16; ++spare) {
    live_session_destroy(f.session);
    f.session = NULL;
    CHECK(create(&f) == LIVE_OK);
    CHECK(live_session_offer(f.session, offer_sdp, buffer, size - 1) ==
          LIVE_BUFFER_TOO_SMALL);
    CHECK(live_session_state(f.session) == LIVE_NEW);
    memset(buffer, 'x', sizeof(buffer));
    CHECK(live_session_offer(f.session, offer_sdp, buffer, size + spare) ==
          LIVE_OK);
    CHECK(!memcmp(buffer, expected, size) && buffer[size + spare] == 'x');
  }
cleanup:
  live_session_destroy(f.session);
  return failed;
}

/* The fork raises upstream's eight tools in 4,096 bytes (openai-live #202). */
static int test_function_tool_limits(void) {
  static char tools[LIVE_MAX_FUNCTION_TOOLS_BYTES + 64];
  int failed = 0;
  fixture_t f = {0};
  cJSON *root = NULL;
  cJSON_Hooks hooks = {counting_malloc, counting_free};
  live_config_t config = {.model = "fixture-model",
                          .responses_model = "fixture-responses",
                          .responses_web_search = true,
                          .responses_tools_json = tools,
                          .send = send_message};
  CHECK(make_tools(tools, sizeof(tools), LIVE_MAX_FUNCTION_TOOLS,
                   LIVE_MAX_FUNCTION_TOOLS_BYTES,
                   false) == LIVE_MAX_FUNCTION_TOOLS_BYTES);
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  root = cJSON_Parse(buffer);
  const cJSON *responses =
      get(get(get(root, "session"), "delegation"), "responses");
  const cJSON *list = get(responses, "tools");
  // The hosted web_search comes after the client tools and is not counted.
  CHECK(cJSON_GetArraySize(list) == LIVE_MAX_FUNCTION_TOOLS + 1);
  CHECK(equals(cJSON_GetArrayItem(list, LIVE_MAX_FUNCTION_TOOLS - 1), "name",
               "tool_15"));
  CHECK(equals(cJSON_GetArrayItem(list, LIVE_MAX_FUNCTION_TOOLS), "type",
               "web_search"));
  CHECK(cJSON_IsFalse(get(responses, "parallel_tool_calls")));
  cJSON_Delete(root);
  root = NULL;
  live_session_destroy(f.session);
  f.session = NULL;
  // The configuration's tree is freed by the offer, not kept for the
  // session (openai-live #202).
  cJSON_InitHooks(&hooks);
  heap_now = heap_peak = 0;
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  size_t configured = heap_now;
  heap_peak = heap_now;
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  CHECK(configured > LIVE_MAX_FUNCTION_TOOLS_BYTES && heap_now == 0);
  // The request is printed into the caller's buffer, not into the heap.
  CHECK(heap_peak - configured < 1024);
  cJSON_InitHooks(NULL);
  live_session_destroy(f.session);
  f.session = NULL;
  // One byte more, one tool more, or a repeated name is refused.
  CHECK(make_tools(tools, sizeof(tools), LIVE_MAX_FUNCTION_TOOLS,
                   LIVE_MAX_FUNCTION_TOOLS_BYTES + 1, false));
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(
      make_tools(tools, sizeof(tools), LIVE_MAX_FUNCTION_TOOLS + 1, 0, false));
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(make_tools(tools, sizeof(tools), 2, 0, true));
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  CHECK(f.session == NULL);
cleanup:
  cJSON_InitHooks(NULL);
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static bool strips(const char *json, const char *expected) {
  size_t length = 0;
  char *copy = live_json_without_tools(json, strlen(json), &length);
  bool same =
      expected ? copy && length == strlen(expected) && !strcmp(copy, expected)
               : !copy;
  free(copy);
  return same;
}

/* The server repeats the session with its function definitions in
 * session.started and session.closed; the core leaves them out of its tree
 * (openai-live #202). */
static int test_events_without_tools(void) {
  static char event[LIVE_MAX_JSON_BYTES];
  int failed = 0;
  fixture_t f = {0};
  cJSON *full = NULL;
  cJSON_Hooks hooks = {counting_malloc, counting_free};
  CHECK(strips("{\"a\":{\"tools\" : [{\"x\":\"]\\\"}\"}],\"b\":1}}",
               "{\"a\":{\"tools\" : [],\"b\":1}}"));
  CHECK(strips("{\"tools\":{\"k\":[1,{}]},\"t\":[\"tools\"]}",
               "{\"tools\":{},\"t\":[\"tools\"]}"));
  // Text that only looks like the key, a scalar value, nothing to drop.
  CHECK(strips("{\"say\":\"\\\"tools\\\":[1]\",\"tools\":null}", NULL));
  CHECK(strips("{\"tools\":[]}", NULL));
  // Not balanced, or with a NUL byte: left for the parser to reject.
  CHECK(strips("{\"tools\":[{\"a\":1}}", NULL));
  CHECK(strips("{\"tools\":[\"open]}", NULL));
  CHECK(!live_json_without_tools("{\"tools\":[1]}\0", 14, &(size_t){0}));

  CHECK(!make_waiting(&f));
  int n = snprintf(event, sizeof(event),
                   "{\"type\":\"session.started\",\"session\":{\"id\":"
                   "\"opaque-42\",\"model\":\"fixture-model\",\"delegation\":"
                   "{\"type\":\"responses\",\"responses\":{\"model\":"
                   "\"fixture-responses\",\"tools\":");
  CHECK(n > 0);
  size_t length = (size_t)n;
  // Schemas of many small values, as the board's tools are.
  for (int i = 0; i < LIVE_MAX_FUNCTION_TOOLS; ++i) {
    n = snprintf(
        event + length, sizeof(event) - length,
        "%s{\"type\":\"function\",\"name\":\"tool_%02d\",\"parameters\":"
        "{\"type\":\"object\",\"properties\":{\"a\":{\"type\":"
        "\"integer\"},\"b\":{\"type\":\"string\",\"enum\":[\"x\",\"y\","
        "\"z\"]}},\"required\":[\"a\",\"b\"],\"additionalProperties\":"
        "false},\"strict\":true}",
        i ? "," : "[", i);
    CHECK(n > 0 && (size_t)n < sizeof(event) - length);
    length += (size_t)n;
  }
  CHECK(length + 6 < sizeof(event));
  memcpy(event + length, "]}}}}", 6);
  length += 5;
  cJSON_InitHooks(&hooks);
  heap_now = heap_peak = 0;
  full = cJSON_ParseWithLength(event, length);
  size_t full_peak = heap_peak;
  cJSON_Delete(full);
  full = NULL;
  heap_now = heap_peak = 0;
  live_result_t result = live_session_receive(f.session, event, length);
  size_t receive_peak = heap_peak;
  cJSON_InitHooks(NULL);
  // A tree of the whole event takes several times its length; the tree of
  // the event without its tools is a small part of that.
  CHECK(full_peak > 3 * length);
  CHECK(receive_peak < 1024 && 10 * receive_peak < full_peak);
  CHECK(result == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  // The callback still sees the event as it came.
  CHECK(f.events == 1 && !strcmp(f.type, "session.started"));
  CHECK(!strncmp(f.event, event, sizeof(f.event) - 1));
  // The values left out of the tree are still checked: a decoded NUL and
  // nesting past 32 levels inside "tools" reject the event.
  static const char nul[] = "{\"type\":\"test\",\"tools\":[\"\\u0000\"]}";
  CHECK(live_session_receive(f.session, nul, strlen(nul)) == LIVE_INVALID_JSON);
  for (int levels = 32; levels <= 33; ++levels) {
    // The outer object is one level; the arrays in "tools" are the rest.
    n = snprintf(event, sizeof(event), "{\"type\":\"test\",\"tools\":");
    length = (size_t)n;
    for (int i = 1; i < levels; ++i)
      event[length++] = '[';
    for (int i = 1; i < levels; ++i)
      event[length++] = ']';
    event[length++] = '}';
    CHECK(live_session_receive(f.session, event, length) ==
          (levels > 32 ? LIVE_LIMIT_EXCEEDED : LIVE_OK));
  }
  CHECK(f.events == 2 && !strcmp(f.type, "test"));
cleanup:
  cJSON_InitHooks(NULL);
  cJSON_Delete(full);
  live_session_destroy(f.session);
  return failed;
}

static int test_signaling_errors_and_retry(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(create(&f) == LIVE_OK);
  CHECK(live_session_mute(f.session, true) == LIVE_INVALID_STATE);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  CHECK(strstr(buffer, "\"delegation\":{\"type\":\"client\"}") != NULL);
  CHECK(live_session_answer(f.session, 401, "not JSON", 8, sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_HTTP_ERROR);
  CHECK(live_session_answer(f.session, 200, answer, strlen(answer), sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_HTTP_ERROR);
  CHECK(live_session_answer(f.session, 201, "{}", 2, sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_INVALID_JSON);
  CHECK(live_session_answer(f.session, 201, answer, strlen(answer), sdp_buffer,
                            2) == LIVE_BUFFER_TOO_SMALL);
  CHECK(live_session_state(f.session) == LIVE_SIGNALING);
  CHECK(!strcmp(live_session_id(f.session), ""));
  CHECK(live_session_answer(f.session, 201, answer, strlen(answer), sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_OK);
  CHECK(!strcmp(sdp_buffer, "v=0\r\nanswer\r\n"));
  CHECK(!strcmp(live_session_id(f.session), "opaque-42"));
  CHECK(live_session_state(f.session) == LIVE_WAITING);
  CHECK(live_session_mute(f.session, true) == LIVE_INVALID_STATE);
  CHECK(f.sends == 0); // No session.start is emitted on the WebRTC channel.
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_lifecycle(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(!make_waiting(&f));
  CHECK(receive(&f, started) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  CHECK(live_session_mute(f.session, true) == LIVE_OK);
  CHECK(!strcmp(
      f.sent,
      "{\"type\":\"session.input_audio.mute\",\"event_id\":\"sdk_1\"}"));
  CHECK(live_session_mute(f.session, false) == LIVE_OK);
  CHECK(!strcmp(
      f.sent,
      "{\"type\":\"session.input_audio.unmute\",\"event_id\":\"sdk_2\"}"));
  CHECK(live_session_close(f.session) == LIVE_OK);
  CHECK(!strcmp(f.sent, "{\"type\":\"session.close\",\"event_id\":\"sdk_3\"}"));
  CHECK(live_session_state(f.session) == LIVE_CLOSING);
  CHECK(!live_session_finalized(f.session));
  CHECK(live_session_mute(f.session, false) == LIVE_INVALID_STATE);
  CHECK(receive(&f, closed) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_CLOSED);
  CHECK(live_session_finalized(f.session));
  CHECK(!strcmp(f.event, closed)); // Final usage and reason remain available.
  CHECK(live_session_transport_closed(f.session) == LIVE_OK);
  CHECK(live_session_finalized(f.session));
  CHECK(receive(&f, started) == LIVE_INVALID_STATE);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_forward_compatible_events(void) {
  int failed = 0;
  fixture_t f = {0};
  static const char unknown[] =
      "{\"type\":\"future.event\",\"nested\":{\"delta\":\"a\\nb\"}}";
  static const char error[] = "{\"type\":\"error\",\"error\":{\"code\":\"event_"
                              "not_allowed\",\"client_event_id\":\"sdk_1\"}}";
  CHECK(!make_waiting(&f));
  CHECK(receive(&f, started) == LIVE_OK);
  CHECK(receive(&f, unknown) == LIVE_OK);
  CHECK(!strcmp(f.event, unknown));
  CHECK(!strcmp(f.type, "future.event"));
  CHECK(receive(&f, error) == LIVE_OK);
  CHECK(!strcmp(f.event, error));
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  CHECK(!live_session_finalized(f.session));
  CHECK(f.events == 3);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_invalid_messages(void) {
  int failed = 0;
  fixture_t f = {0};
  const char *invalid[] = {
      "[]",
      "{}",
      "{\"type\":1}",
      "{\"type\":\"x\"}garbage",
      "{\"type\":\"x\"}{\"type\":\"y\"}",
      "{\"type\":\"x\",\"type\":\"y\"}",
      "{\"type\":\"session.started\",\"session\":{\"id\":\"other\"}}",
      "{\"type\":\"session.started\",\"session\":{\"id\":\"opaque-42\",\"id\":"
      "\"other\"}}",
      "{\"type\":\"session.closed\",\"session\":{\"id\":\"opaque-42\"}}",
      "{\"type\":\"session.started\\u0000spoof\",\"session\":{\"id\":\"opaque-"
      "42\"}}",
      "{\"type\":\"bad\nstring\"}",
      "{\"type\":\"unterminated}",
  };
  CHECK(!make_waiting(&f));
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
    CHECK(receive(&f, invalid[i]) == LIVE_INVALID_JSON);
    CHECK(live_session_state(f.session) == LIVE_WAITING);
  }
  char raw_nul[] = {'{', '}', 0, ' '};
  CHECK(live_session_receive(f.session, raw_nul, sizeof(raw_nul)) ==
        LIVE_INVALID_JSON);
  CHECK(live_session_receive(f.session, NULL, 1) == LIVE_INVALID_ARGUMENT);
  CHECK(live_session_receive(f.session, buffer, 0) == LIVE_INVALID_ARGUMENT);
  CHECK(f.events == 0);
  CHECK(receive(&f, "{\"type\":\"valid\",\"escaped\":\"\\\\u0000\"} \n") ==
        LIVE_OK);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_resource_bounds(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(!make_waiting(&f));
  memset(buffer, ' ', sizeof(buffer));
  CHECK(live_session_receive(f.session, buffer, sizeof(buffer)) ==
        LIVE_LIMIT_EXCEEDED);
  const char prefix[] = "{\"type\":\"future\",\"data\":";
  size_t offset = strlen(prefix);
  memcpy(buffer, prefix, offset);
  memset(buffer + offset, '[', 33);
  memset(buffer + offset + 33, ']', 33);
  buffer[offset + 66] = '}';
  CHECK(live_session_receive(f.session, buffer, offset + 67) ==
        LIVE_LIMIT_EXCEEDED);
  CHECK(live_session_state(f.session) == LIVE_WAITING);
  CHECK(f.events == 0);
  // The root object plus 31 arrays reaches, but does not exceed, the limit.
  memset(buffer + offset, '[', 31);
  memset(buffer + offset + 31, ']', 31);
  buffer[offset + 62] = '}';
  CHECK(live_session_receive(f.session, buffer, offset + 63) == LIVE_OK);
  memset(buffer + offset + 63, ' ', LIVE_MAX_JSON_BYTES - offset - 63);
  CHECK(live_session_receive(f.session, buffer, LIVE_MAX_JSON_BYTES) ==
        LIVE_OK);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_send_failure_and_disconnect(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(!make_waiting(&f));
  CHECK(receive(&f, started) == LIVE_OK);
  f.send_status = -1;
  CHECK(live_session_close(f.session) == LIVE_SEND_ERROR);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  f.send_status = 0;
  CHECK(live_session_close(f.session) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_CLOSING);
  CHECK(receive(&f, started) == LIVE_INVALID_STATE);
  CHECK(live_session_transport_closed(f.session) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_CLOSED);
  CHECK(!live_session_finalized(f.session));
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_server_initiated_close(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(!make_waiting(&f));
  CHECK(receive(&f, closed) == LIVE_OK);
  CHECK(live_session_finalized(f.session));
  CHECK(live_session_state(f.session) == LIVE_CLOSED);
  CHECK(f.sends == 0);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_callback_reentry(void) {
  int failed = 0;
  fixture_t f = {0};
  CHECK(!make_waiting(&f));
  f.check_reentry = true;
  CHECK(receive(&f, started) == LIVE_OK);
  CHECK(f.reentry == LIVE_BUSY && f.destroy_reentry == LIVE_BUSY);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  CHECK(live_session_mute(f.session, true) == LIVE_OK);
  CHECK(f.reentry == LIVE_BUSY && f.destroy_reentry == LIVE_BUSY);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
cleanup:
  live_session_destroy(f.session);
  return failed;
}

static int test_commentary(void) {
  int failed = 0;
  fixture_t f = {0};
  cJSON *root = NULL;
  char maximum[LIVE_MAX_COMMENTARY_BYTES + 1];
  char oversized[LIVE_MAX_COMMENTARY_BYTES + 2];
  const char text[] = "Hey. A \"quiet\" moment.\nWhere shall we wander?";
  CHECK(live_session_commentary(NULL, text) == LIVE_INVALID_ARGUMENT);
  CHECK(!make_waiting(&f));
  CHECK(live_session_commentary(f.session, text) == LIVE_INVALID_STATE);
  CHECK(f.sends == 0);
  CHECK(receive(&f, started) == LIVE_OK);
  CHECK(live_session_commentary(f.session, NULL) == LIVE_INVALID_ARGUMENT);
  CHECK(live_session_commentary(f.session, "") == LIVE_INVALID_ARGUMENT);
  memset(oversized, 'x', sizeof(oversized) - 1);
  oversized[sizeof(oversized) - 1] = 0;
  CHECK(live_session_commentary(f.session, oversized) == LIVE_LIMIT_EXCEEDED);
  CHECK(f.sends == 0);
  f.check_reentry = true;
  CHECK(live_session_commentary(f.session, text) == LIVE_OK);
  CHECK(f.reentry == LIVE_BUSY && f.destroy_reentry == LIVE_BUSY);
  root = cJSON_Parse(f.sent);
  CHECK(root && cJSON_GetArraySize(root) == 4);
  CHECK(equals(root, "type", "session.commentary.append"));
  CHECK(equals(root, "content", text));
  CHECK(equals(root, "event_id", "sdk_1"));
  CHECK(cJSON_IsNull(get(root, "delegation_id")));
  cJSON_Delete(root);
  root = NULL;
  memset(maximum, '\x01', sizeof(maximum) - 1); // Six-byte JSON escapes.
  maximum[sizeof(maximum) - 1] = 0;
  CHECK(live_session_commentary(f.session, maximum) == LIVE_OK);
  root = cJSON_Parse(f.sent);
  CHECK(root && equals(root, "content", maximum));
  CHECK(equals(root, "event_id", "sdk_2"));
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  f.send_status = -1;
  CHECK(live_session_commentary(f.session, text) == LIVE_SEND_ERROR);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  f.send_status = 0;
  CHECK(live_session_close(f.session) == LIVE_OK);
  CHECK(live_session_commentary(f.session, text) == LIVE_INVALID_STATE);
  CHECK(live_session_transport_closed(f.session) == LIVE_OK);
  CHECK(live_session_commentary(f.session, text) == LIVE_INVALID_STATE);
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static int test_standby_lifecycle(void) {
  static const char resumed[] =
      "{\"type\":\"session.resumed\",\"event_id\":\"wake\"}";
  static const char paused[] =
      "{\"type\":\"session.paused\",\"event_id\":\"idle\"}";
  fixture_t f = {0};
  cJSON *root = NULL;
  int failed = 0;
  live_config_t config = {.model = "fixture-model",
                          .send = send_message,
                          .on_event = on_event,
                          .context = &f,
                          .idle_timeout_s = 30};
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.wake_on_speech = true;
  config.idle_timeout_s = 4;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.idle_timeout_s = 61;
  CHECK(live_session_create(&config, &f.session) == LIVE_INVALID_ARGUMENT);
  config.idle_timeout_s = 30;
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  root = cJSON_Parse(buffer);
  const cJSON *session = get(root, "session");
  CHECK(equals(get(session, "wake_policy"), "type", "speech"));
  const cJSON *timeout = get(session, "idle_timeout_s");
  CHECK(cJSON_IsNumber(timeout) && timeout->valueint == 30);
  CHECK(live_session_answer(f.session, 201, answer, strlen(answer), sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_OK);
  CHECK(receive(&f, started) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  CHECK(live_session_in_standby(f.session));
  CHECK(live_session_commentary(f.session, "Hello") == LIVE_INVALID_STATE);
  CHECK(live_session_mute(f.session, true) == LIVE_OK);
  CHECK(live_session_mute(f.session, false) == LIVE_OK);
  // Live can deliver an opening turn before its first pause/resume cycle.
  const char transcript[] =
      "{\"type\":\"session.input_transcript.delta\",\"delta\":\"Hello\"}";
  CHECK(receive(&f, transcript) == LIVE_OK);
  CHECK(!live_session_in_standby(f.session));
  CHECK(live_session_commentary(f.session, "Hello") == LIVE_OK);
  CHECK(receive(&f, "{\"type\":\"session.paused\"}") == LIVE_INVALID_JSON);
  CHECK(!live_session_in_standby(f.session));
  CHECK(receive(&f, paused) == LIVE_OK);
  CHECK(!strcmp(f.type, "session.paused"));
  CHECK(live_session_in_standby(f.session));
  CHECK(live_session_state(f.session) == LIVE_ACTIVE);
  CHECK(!strcmp(live_session_id(f.session), "opaque-42"));
  CHECK(receive(&f, transcript) == LIVE_OK);
  CHECK(live_session_in_standby(f.session));
  CHECK(receive(&f, resumed) == LIVE_OK);
  CHECK(!live_session_in_standby(f.session));
  CHECK(receive(&f, paused) == LIVE_OK);
  CHECK(live_session_close(f.session) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_CLOSING);
  CHECK(receive(&f, resumed) == LIVE_OK);
  CHECK(live_session_state(f.session) == LIVE_CLOSING);
  CHECK(receive(&f, closed) == LIVE_OK);
  CHECK(live_session_finalized(f.session));
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static int test_gpt_6_2_developer_prefix(void) {
  fixture_t f = {0};
  cJSON *root = NULL;
  int failed = 0;
  char prompt[] = "Use tools for \"current\" facts.";
  live_config_t config = {.model = "gpt-live-1.1",
                          .instructions = "Speak naturally.",
                          .responses_model = "gpt-6.2-sol-2026-11-17",
                          .send = send_message,
                          .responses_instructions = prompt};
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  prompt[0] = 'X';
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  root = cJSON_Parse(buffer);
  const cJSON *session = get(root, "session");
  const cJSON *input = get(session, "input");
  const cJSON *message = cJSON_GetArrayItem(input, 0);
  const cJSON *part = cJSON_GetArrayItem(get(message, "content"), 0);
  CHECK(equals(session, "instructions", config.instructions));
  CHECK(cJSON_IsArray(input) && cJSON_GetArraySize(input) == 1);
  CHECK(equals(message, "type", "message"));
  CHECK(equals(message, "role", "developer"));
  CHECK(equals(part, "type", "input_text"));
  CHECK(equals(part, "text", "Use tools for \"current\" facts."));
  CHECK(!get(get(get(session, "delegation"), "responses"), "instructions"));
  CHECK(!get(session, "wake_policy") && !get(session, "idle_timeout_s"));
cleanup:
  cJSON_Delete(root);
  live_session_destroy(f.session);
  return failed;
}

static int test_instant_connect(void) {
  int failed = 0;
  fixture_t f = {0};
  live_config_t config = {.send = send_message,
                          .context = &f,
                          .wake_on_speech = true,
                          .idle_timeout_s = 30};
  const char ticket_json[] =
      "{\"id\":\"a-b_C\",\"expires_at\":2000000000,"
      "\"transport\":{\"type\":\"webrtc\",\"sdp\":\"answer\"}}";
  live_connection_t ticket = {0};
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  CHECK(strstr(buffer, "\"model\":\"gpt-live-1.2\"") &&
        strstr(buffer, "\"wake_policy\""));
  CHECK(!strstr(buffer, "instant_connect"));
  CHECK(live_session_answer(f.session, 201, ticket_json, strlen(ticket_json),
                            sdp_buffer,
                            sizeof(sdp_buffer)) == LIVE_INVALID_JSON);
  CHECK(live_connection_answer(f.session, 201, answer, strlen(answer),
                               sdp_buffer, sizeof(sdp_buffer),
                               &ticket) == LIVE_INVALID_JSON);
  const char *bad[] = {
      "\"expires_at\":-1", "\"expires_at\":1.5", "\"expires_at\":1e99",
      "\"expires_at\":1,\"expires_at\":2", "\"expires_at\":\"123\""};
  for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
    snprintf(
        buffer, sizeof(buffer),
        "{\"id\":\"ok\",%s,\"transport\":{\"type\":\"webrtc\",\"sdp\":\"x\"}}",
        bad[i]);
    CHECK(live_connection_answer(f.session, 201, buffer, strlen(buffer),
                                 sdp_buffer, sizeof(sdp_buffer),
                                 &ticket) == LIVE_INVALID_JSON);
  }
  CHECK(live_connection_answer(f.session, 201, ticket_json, strlen(ticket_json),
                               sdp_buffer, 1,
                               &ticket) == LIVE_BUFFER_TOO_SMALL);
  CHECK(!ticket.id[0] && live_session_state(f.session) == LIVE_SIGNALING);
  CHECK(live_connection_answer(f.session, 201, ticket_json, strlen(ticket_json),
                               sdp_buffer, sizeof(sdp_buffer),
                               &ticket) == LIVE_OK);
  CHECK(!strcmp(ticket.id, "a-b_C") && ticket.expires_at == 2000000000);
  CHECK(!strcmp(sdp_buffer, "answer") && !*live_session_id(f.session));
  CHECK(live_session_state(f.session) == LIVE_WAITING);
  CHECK(
      receive(&f, "{\"type\":\"session.started\",\"session\":{\"id\":\"\"}}") ==
      LIVE_INVALID_JSON);
  CHECK(receive(&f, started) == LIVE_OK && live_session_in_standby(f.session));
  CHECK(!strcmp(live_session_id(f.session), "opaque-42"));
  CHECK(receive(
            &f,
            "{\"type\":\"session.started\",\"session\":{\"id\":\"other\"}}") ==
        LIVE_INVALID_JSON);
  CHECK(receive(&f, closed) == LIVE_OK && live_session_finalized(f.session));
cleanup:
  live_session_destroy(f.session);
  return failed;
}

/* Upstream binds the ID of a ticket's session to session.started; the fork
 * reads that event without the tools it repeats (openai-live #202). */
static int test_instant_connect_with_tools(void) {
  int failed = 0;
  fixture_t f = {0};
  live_config_t config = {.send = send_message,
                          .on_event = on_event,
                          .context = &f,
                          .responses_model = "fixture-responses"};
  const char ticket_json[] =
      "{\"id\":\"ticket\",\"expires_at\":2000000000,"
      "\"transport\":{\"type\":\"webrtc\",\"sdp\":\"answer\"}}";
  live_connection_t ticket = {0};
  CHECK(live_session_create(&config, &f.session) == LIVE_OK);
  CHECK(live_session_offer(f.session, offer_sdp, buffer, sizeof(buffer)) ==
        LIVE_OK);
  CHECK(live_connection_answer(f.session, 201, ticket_json, strlen(ticket_json),
                               sdp_buffer, sizeof(sdp_buffer),
                               &ticket) == LIVE_OK);
  // An event refused for its tools leaves the ID unbound.
  CHECK(receive(&f, "{\"type\":\"session.started\",\"session\":{\"id\":"
                    "\"other\",\"tools\":[\"\\u0000\"]}}") ==
        LIVE_INVALID_JSON);
  CHECK(!f.events && !*live_session_id(f.session));
  CHECK(receive(&f, "{\"type\":\"session.started\",\"session\":{\"tools\":["
                    "{\"id\":\"tool\"}],\"id\":\"opaque-42\"}}") == LIVE_OK);
  CHECK(!strcmp(live_session_id(f.session), "opaque-42"));
  CHECK(f.events == 1 && strstr(f.event, "[{\"id\":\"tool\"}]"));
  CHECK(receive(&f, closed) == LIVE_OK && live_session_finalized(f.session));
cleanup:
  live_session_destroy(f.session);
  return failed;
}

int live_run_tests(bool verbose) {
  const struct {
    const char *name;
    int (*run)(void);
  } tests[] = {
      {"instant connect", test_instant_connect},
      {"instant connect with tools", test_instant_connect_with_tools},
      {"configuration and offer", test_configuration_and_offer},
      {"invalid configuration", test_invalid_configuration},
      {"speech eagerness", test_speech_eagerness},
      {"optional Responses settings", test_responses_defaults},
      {"offer room", test_offer_room},
      {"function tool limits", test_function_tool_limits},
      {"events without tools", test_events_without_tools},
      {"signaling errors and retry", test_signaling_errors_and_retry},
      {"lifecycle and graceful close", test_lifecycle},
      {"forward compatible events", test_forward_compatible_events},
      {"invalid messages", test_invalid_messages},
      {"resource bounds", test_resource_bounds},
      {"send failure and disconnect", test_send_failure_and_disconnect},
      {"server initiated close", test_server_initiated_close},
      {"callback reentry", test_callback_reentry},
      {"frontend commentary", test_commentary},
      {"standby lifecycle", test_standby_lifecycle},
      {"GPT-6.2 developer prefix", test_gpt_6_2_developer_prefix},
  };
  int failed = 0;
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
    int result = tests[i].run();
    failed += result;
    if (verbose)
      printf("%s: %s\n", result ? "FAIL" : "PASS", tests[i].name);
  }
  return failed;
}
