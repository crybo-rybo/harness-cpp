# harness-cpp guide

See the [cookbook](cookbook.md) for complete programs and build commands.
The headers under
[include/harnesscpp/](../include/harnesscpp/) document every type and option.

- [How it fits together](#how-it-fits-together)
- [Choose a model](#choose-a-model)
- [Declare tools](#declare-tools)
- [Process JSON records and receive bytes](#process-json-records-and-receive-bytes)
- [Have the provider enforce a schema](#have-the-provider-enforce-a-schema)
- [Refuse or limit tool calls](#refuse-or-limit-tool-calls)
- [Get a typed answer](#get-a-typed-answer)
- [Run in a main loop](#run-in-a-main-loop)
- [Run slow tools without blocking update()](#run-slow-tools-without-blocking-update)
- [Run several characters](#run-several-characters)
- [Limit the history](#limit-the-history)
- [Handle errors](#handle-errors)
- [Save a conversation](#save-a-conversation)
- [Test without a model](#test-without-a-model)

## How it fits together

| Object | What it is |
|---|---|
| `ToolRegistry` | The tools the model may call |
| `Harness` | A connection to one model server, with a default model and tools. Owns a network thread |
| `Conversation` | A system prompt and the message history, with its own model and tools if you like. Many can share a Harness |
| `Turn` | One message and everything up to its final answer, tool calls included |

A turn either succeeds and commits its messages to the conversation, or fails and
commits nothing.

Use a Harness and its conversations from one thread, and destroy the Harness
before anything its tools and callbacks refer to.

`harnesscpp::` is the conversation with the model. `schemacpp::` is C++ types as JSON:
the annotations, and what a tool returns. `<harnesscpp/harnesscpp.hpp>` includes both. The
[schema-cpp v0.12.0 guide](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md)
lists every supported type and annotation.

## Choose a model

Use the [provider guide](providers.md) for Anthropic Messages and
OpenAI-compatible Chat Completions. For a local Ollama server, start with
the following configuration.

```cpp
harnesscpp::Config config{
    .base_url = "http://127.0.0.1:11434/v1",
    .model = "qwen2.5:7b",
    .dialect = harnesscpp::ProviderDialect::openai_compatible,
};
```

`Config` also holds sampling, opt-in Anthropic prompt caching
(`prompt_caching = true`), retries, timeouts, size limits, a proxy, a CA bundle, and
extra headers, all documented in [config.hpp](../include/harnesscpp/config.hpp).
`sampling.max_tokens` defaults to 4096. A slow local model can need a longer
`timeouts.idle`.

`Harness::validate(config)` checks a configuration without starting anything.

## Declare tools

Annotate a function with `schemacpp::tool` and register it:

```cpp
[[= schemacpp::tool{"Get the current weather in a city"}]]
std::string weather(std::string city);

harnesscpp::ToolRegistry tools;
const auto added = tools.add<^^weather>();
if (!added) {
  std::cerr << harnesscpp::describe(added.error()) << '\n';
  return 1;
}
```

You can also register a namespace, an object or a set of tools. Choose the
form that matches your input. Each row is an alternative.

| Input | Registration |
|---|---|
| All annotated functions in a namespace | `auto added = tools.add<^^weather_tools>();` |
| An object that the registry will own | `auto added = tools.add(std::move(greenhouse));` |
| A shared object that you still use | `auto added = tools.add(shared_greenhouse);` |
| All tools from a `schemacpp::ToolSet` | `auto added = tools.add(std::move(tool_set));` |

Other modules can bind their tools with schemacpp alone. Move everything they give
you into one call. Each argument is a `schemacpp::BoundTool`, a `std::vector` of
them or a `schemacpp::ToolSet`, bound with no context or with
`harnesscpp::ToolCallContext`.

```cpp
auto weather_tools = schemacpp::bind<^^weather>();
auto added = tools.add(std::move(weather_tools), std::move(tool_set), std::move(tool));
```

See [Using MCP server tools](mcp.md) for a batch discovered on an MCP client
and registered alongside a local function.

The handlers are move-only, so an lvalue does not compile. The call consumes every
argument even when it fails, so bind the tools again before you retry.

Each `add()` returns a `harnesscpp::Status`, and registers all of its tools or none.
Tool names must be unique.

A parameter takes the same annotations as a struct member, to describe or
constrain it, and a default argument makes it optional:

```cpp
[[= schemacpp::tool{"Water one bed"}]]
schemacpp::Status water(
    [[= schemacpp::description{"Bed number"}, = schemacpp::range{.min = 1, .max = 3}]]
    std::int32_t bed,
    double liters = 1.0); // optional, because it has a default
```

Take one struct instead when the model should see the defaults, which the schema
shows for a member's initializer but not for a default argument, or when a tool
has several optional arguments: a second default argument does not compile.

```cpp
struct WaterArguments {
  [[= schemacpp::description{"Bed number"}, = schemacpp::range{.min = 1, .max = 3}]]
  std::int32_t bed;
  double liters{1.0}; // optional, and its default is in the schema
};

[[= schemacpp::tool{"Water one bed"}]]
schemacpp::Status water(WaterArguments arguments);
```

Your function only runs with valid arguments. For anything else the model gets
the reason, such as `$.bed must be at most 3`, and can call again.

Decoding is strict by default. For models that quote numbers, booleans, or
nested JSON as strings, any reflected `add()` takes an optional
`schemacpp::DecodeOptions` (such as `{.coerce_scalars = true}` or
`{.coerce_structures = true}`); schemas stay unchanged and constraints and
validators still run on the decoded values. Set `.validate_defaults = true` to
check initializers for omitted or recovered members too.

Tool arguments must be one JSON object without a repeated key at any depth. When they
are not, the model gets an error result that says where the problem is, and the turn
goes on. No handler runs for that call, and its `arguments` are `{}` in `on_tool_call`
and in the history. If you also coerce JSON inside strings, set
`.reject_duplicate_keys = true` to check the decoded strings.

The model reads a string that a tool returns as plain text. It reads any other result
as JSON.

When the name or description is only known at run time, register a callable:

```cpp
harnesscpp::ToolMetadata metadata{
    .name = "water",
    .description = "Water one bed",
};
auto handler = [&](WaterArguments arguments) {
  return pour(arguments);
};

auto added = tools.add<WaterArguments>(metadata, handler);
```

`add_dynamic()` takes a hand-written JSON schema and a JSON handler, for tools
that have no C++ type at all. See
[tool_registry.hpp](../include/harnesscpp/tool_registry.hpp).

A schema lists parameters and members in the order you declare them, and models
generally fill them in that order. Declare what the model should settle first,
such as a reason, before what depends on it, and declare optional members last.
A schema you write yourself for `add_dynamic()` keeps its order too.

`tools.to_json()` exports each tool's input schema. By default, repeated
subobjects appear inline. With a provider that accepts local `$defs` and
`$ref` references, you can share those subobjects within each schema.
Use `schemacpp::SchemaMode::compact` as the second template argument to
`add<^^function, compact>()` or `add<Args, compact>(metadata, handler)`,
or use `add<compact>(toolbox)` after `using schemacpp::SchemaMode::compact;`.
The decoder and handler stay the same.

## Process JSON records and receive bytes

Try [typed_payloads.cpp](../examples/typed_payloads.cpp) from a checkout with
GCC 16.2+ and Ninja. The example runs on loopback without a model or API key.
If your compiler is named `g++`, run `export CXX=g++` first.

```sh
cmake -S . -B build/demo -G Ninja -DCMAKE_CXX_COMPILER="${CXX:-g++-16}" \
  -DHARNESSCPP_BUILD_TESTS=OFF
cmake --build build/demo --target harnesscpp_typed_payloads_example
./build/demo/examples/harnesscpp_typed_payloads_example
```

The tool counts records and passes the caller's metadata through. Use a
reflected struct for the fields you know. Inside it, `JsonObject` and
`JsonArray` let the contents vary. Use `schemacpp::Json` if a value can
also be a scalar or `null`.

```cpp
struct Batch {
  schemacpp::JsonObject metadata;
  schemacpp::JsonArray records;
};
```

1. Register `summarize` and print `tools.to_json()`. Both members are required
   because they have no initializers. Omitting one reports `missing_member`.
2. The first scripted call sends `"records":{}`. It fails with `wrong_type`
   at `$.records` before the tool runs. The model receives
   `$.records must be an array`.
3. The next call sends `"records":[{"id":1},{"id":2}]`. The tool returns a
   count of two and the metadata. The model's last reply is
   `{"count":2,"code":"T0s="}`. `ask<Receipt>()` returns the count and the
   bytes of `OK` in a `std::vector<std::byte>`.

The example imports `schemacpp::annotations` only inside its `batches`
namespace. The qualified `schemacpp::tool` spelling above works too.
Direct decoding preserves raw JSON spelling by default. harness-cpp delivers
canonical arguments. See [raw JSON and duplicate keys](schemacpp.md#raw-json-and-duplicate-keys)
for the difference, and [bytes and size limits](schemacpp.md#bytes-and-size-limits)
for decoded-size checks and encoded byte budgets.

## Have the provider enforce a schema

Claude and OpenAI can hold a model to a schema while it writes. Both take only part of
JSON Schema for this. `schemacpp::SchemaMode::strict` generates a schema in that part:

```cpp
using schemacpp::SchemaMode::strict;

auto added = tools.add<^^water, strict>();
auto answer = harness.ask<Verdict, strict>(conversation, question);
```

A strict tool is sent with `"strict":true`. `add<Args, strict>(metadata, handler)` and
`add<strict>(toolbox)` do the same. Other tools are sent without it, and the model can
then miss the schema.

A typed answer goes through the provider's structured outputs in every mode. In strict
mode its schema is sent as it is, with `"strict":true` on the OpenAI-compatible
dialect. Otherwise harness-cpp rewrites for Claude what Claude refuses and sends the
OpenAI-compatible dialect the schema without `"strict":true`.

- Every member is required. A default and a rule without a usable keyword, such as
  a `range`, move into the description. Your C++ type still checks every call and
  answer, so a value out of range goes back to the model as before.
- A type that has no strict form does not compile, and the error names the member.
  Maps, `Json`, tuples and recursive types are such types, and so is a parameter
  with a default argument.
- Providers limit the strict tools and optional members in a request. See the
  [schema-cpp guide](https://github.com/crybo-rybo/schema-cpp/blob/v0.12.0/docs/guide.md#strict-schemas).
- If Claude cannot match a schema, none of that response's tools run. A typed turn asks
  again, which costs one of `Config::max_tool_rounds`. Any other turn fails with
  `protocol`, and `provider_detail` is `anthropic:schema_enforcement_failed`.

For a schema you wrote yourself, set `ToolDefinition::strict` or
`ResponseFormat::strict`. A tool bound with `schemacpp::bind` and then moved into
the registry is sent without `"strict":true`, because a `BoundTool` does not record
its mode. Register the function itself instead.

## Refuse or limit tool calls

A tool refuses a call by returning an error. The model reads the text, and the
turn goes on:

```cpp
return schemacpp::fail("only 5 liters are left");
```

To decide before a tool runs, use `on_tool_request`:

```cpp
harnesscpp::TurnCallbacks callbacks;
callbacks.on_tool_request = [&](const harnesscpp::ToolRequest& request)
    -> std::optional<harnesscpp::ToolRejection> {
  if (request.context.tool_name == "water" && !user_confirmed) {
    harnesscpp::ToolRejection rejection;
    rejection.model_message = "the user has not confirmed";
    return rejection;
  }
  return std::nullopt;
};

auto turn = harness.send(conversation, text, std::move(callbacks));
```

`Config::max_tool_calls_per_turn` limits the calls in one turn, and
`Config::max_tool_rounds` (8 by default) limits the round trips. Once a turn spends
its call limit, follow-up requests disable further tool calls on the wire
(`tool_choice: "none"` / `{"type": "none"}`). harness-cpp cannot undo what a tool
already did when a turn fails or is cancelled.

## Get a typed answer

```cpp
struct Verdict {
  // Declared first, so the model gives its reason before its verdict
  [[= schemacpp::description{"One sentence explaining why"}]] std::string reason;
  [[= schemacpp::description{"Is the claim true?"}]] bool supported;
};

const std::string question = "Is the moon made of cheese?";
const auto answer = harness.ask<Verdict>(conversation, question);
if (!answer) {
  std::cerr << harnesscpp::describe(answer.error()) << '\n';
  return 1;
}

const Verdict& verdict = answer->value;
std::cout << verdict.reason << '\n';
```

The model can still call your tools first. The struct's schema goes out through the
provider's structured outputs, and every answer is also decoded and checked here.
One that fails goes back to the model with the reason and the schema. Each correction
costs one of `Config::max_tool_rounds`, and a turn that runs out of rounds fails with
`max_tool_rounds`. Only the accepted answer enters the history.

In your main loop, pass `harnesscpp::AnswerCallbacks<Verdict>` to `send<Verdict>()`
to receive the same result through `on_finished`.
When migrating from v0.14.0, remove `AnswerCallbacks<T>::on_text_delta`.
Typed turns withhold JSON until it passes validation. Plain `send()` still streams text.

`ask<Answer>()`, `send<Answer>()`, and
`harnesscpp::response_format<Answer>()` also take an optional
`schemacpp::DecodeOptions` (strict by default; the schema is unchanged).

By default both dialects send the response format alongside any registered tools.
If an OpenAI-compatible server skips tools when it sees the format, set
`config.defer_answer_format = true` to ask for the answer in a separate request.
This can cost an extra request even if the model calls no tools.

Ollama can enforce a schema without showing the model its descriptions.
Tell the model in your message what you want in each member.

Claude accepts a smaller part of JSON Schema. A bound such as
`schemacpp::range{.min = 1}` reaches it as a sentence in the member's description, and
your type still enforces it. An answer type cannot be sent to Claude if it holds a map,
a `Json`, `JsonObject` or `JsonArray` member, or itself. The turn is then refused with
`invalid_argument` and the path of the member.

The same compact schema option works on each typed answer API. For example,
a comparison can reuse the definition of `Verdict` twice.

```cpp
struct Comparison {
  Verdict first;
  Verdict second;
};

const std::string claims =
    "Check both claims. The moon is made of cheese. Mars has two moons.";
const auto result = harness.ask<Comparison, schemacpp::SchemaMode::compact>(
    conversation, claims);
```

## Run in a main loop

`send_and_wait()` and `ask()` block. In an application with its own loop, use
`send()`, which returns at once, and call `update()` every frame:

```cpp
harnesscpp::TurnCallbacks callbacks;
callbacks.on_text_delta = [](std::string_view text) {
  std::cout << text << std::flush;
};
callbacks.on_finished = [](harnesscpp::Result<harnesscpp::Completion> done) {
  if (!done) {
    std::cerr << harnesscpp::describe(done.error()) << '\n';
  }
};

const std::string question = "How is the player doing?";
auto turn = harness.send(conversation, question, std::move(callbacks));
if (!turn) {
  std::cerr << harnesscpp::describe(turn.error()) << '\n';
  return 1;
}

harnesscpp::UpdateOptions options;
options.time_budget = std::chrono::milliseconds{2};

// Each frame
harness.update(options);
```

Tools and callbacks run on the thread that calls `update()`.
The time budget cannot interrupt a tool that is already running.

| To | Do |
|---|---|
| Know when a turn is over | Use `on_finished`, or poll `turn->finished()` |
| Stop a turn | `turn->cancel()`. `on_finished` gets a `cancelled` error |
| Keep it running without callbacks | `turn->disconnect()` |
| Stop everything | Destroy the Harness |

Dropping the `Turn` handle does nothing to the turn. A conversation runs one turn
at a time, and a second `send()` on it fails with `busy`.

Different conversations run at the same time. A slow answer or a retry in one of them
does not hold up the rest. An ordinary tool handler runs on your thread and delays
callbacks until it returns; use a [deferred tool](#run-slow-tools-without-blocking-update)
for work that takes longer than a frame. Outcomes arrive in the order in which the
turns finish, not in the order in which you sent them. At most
`limits.max_concurrent_requests` requests are open at once, 4 by default. The rest wait
until one ends. Set it to 1 for a local server that handles one request at a time, as
Ollama does unless `OLLAMA_NUM_PARALLEL` is set. Otherwise a request can reach
`timeouts.idle` while the server still works on others.

## Run slow tools without blocking update()

An ordinary tool returns its result inside `Harness::update()`. When a tool needs a
job on another thread, a network request, or a person's click, register it with
`add_deferred<Args>()` (or `add_deferred_dynamic()` for a hand-written schema). Its
handler receives a move-only `harnesscpp::ToolReply<T>` instead of returning a value,
and may take a leading `const harnesscpp::ToolCallContext&`.

### Offload a job to another thread

Move the `ToolReply<T>` onto a worker thread or thread pool and resolve it with
`complete()` or `fail()` when the job finishes:

```cpp
struct TravelArgs {
  std::string destination;
};

struct TravelResult {
  bool arrived;
};

tools.add_deferred<TravelArgs>(
    {.name = "travel", .description = "Walk somewhere"},
    [&](TravelArgs args, harnesscpp::ToolReply<TravelResult> reply) {
      pool.post([args = std::move(args), reply = std::move(reply)]() mutable {
        if (reply.cancelled()) {
          return;
        }
        if (bridge_is_out(args.destination)) {
          reply.fail("the bridge is out");
        } else {
          reply.complete(TravelResult{.arrived = true});
        }
      });
    });
```

`ToolReply<T>` is thread-safe and resolves at most once. Resolving only hands the
result to the host side; byte-limit checks, `on_tool_call`, and sending the result
to the worker still run on your application thread inside `Harness::update()`.

- Use `ToolReply<void>` for a tool with no return value (`reply.complete()` sends `{}`).
- Use `add_deferred<Args, schemacpp::SchemaMode::strict>()` to send `"strict":true`,
  and `add_deferred_dynamic()` with `ToolReply<schemacpp::Json>` for a hand-written
  schema.
- `reply.stop_token()` returns a `std::stop_token` that requests stop as soon as the
  turn is cancelled, fails, or the `Harness` is destroyed, so background work can
  register a `std::stop_callback` instead of polling `reply.cancelled()`.
- Resolving inside the handler behaves identically to an ordinary tool. Dropping an
  unresolved `ToolReply<T>` sends a tool error to the model so the turn never hangs.
  Resolving after cancellation or teardown does nothing and returns `false`.
- `send_and_wait()` and `ask<T>()` wake automatically when a deferred reply resolves
  from another thread. Never call them when only the waiting thread itself can
  resolve the reply (such as a UI prompt below), or they will block forever.

### Ask a person for approval on the main loop

In a UI or game loop driven by `send()` and `update()`, stash the `ToolReply<T>`
until the user clicks Approve or Deny. Other conversations keep running normally
while the prompt is open:

```cpp
struct PendingApproval {
  PurchaseArgs args;
  harnesscpp::ToolReply<PurchaseResult> reply;
};

std::vector<PendingApproval> approvals;

tools.add_deferred<PurchaseArgs>(
    {.name = "buy_item", .description = "Ask the user to approve a purchase"},
    [&](PurchaseArgs args, harnesscpp::ToolReply<PurchaseResult> reply) {
      approvals.push_back({std::move(args), std::move(reply)});
    });

// Later, when the user clicks Approve or Deny on the main thread:
if (approved) {
  pending.reply.complete(PurchaseResult{.approved = true});
} else {
  pending.reply.fail("the user declined the purchase");
}
```

Try [deferred_tools.cpp](../examples/deferred_tools.cpp) to run both patterns
offline on loopback:

```sh
cmake --build build/dev --target harnesscpp_deferred_tools_example
./build/dev/examples/harnesscpp_deferred_tools_example
```

## Run several characters

Characters can share one Harness and still differ in model, sampling and tools.
Whatever a `ConversationConfig` leaves unset comes from the Harness.

```cpp
class Merchant {
public:
  [[= schemacpp::tool{"Sell an item to the player"}]]
  schemacpp::Status sell(std::string item);
};

const auto mira = std::make_shared<Merchant>();
harnesscpp::ToolRegistry tools;
const auto added = tools.add(mira);
if (!added) {
  std::cerr << harnesscpp::describe(added.error()) << '\n';
  return 1;
}

auto conversation = harnesscpp::Conversation::create({
    .system_prompt = "You are Mira. You sell rope and lamps.",
    .model = "qwen2.5:7b",
    .sampling = harnesscpp::SamplingOverrides{.temperature = 0.8},
    .tools = std::move(tools),
});
```

`sampling` inherits field by field from `Config::sampling`: fields set here override
the Harness, and unset fields keep the Harness's value. Setting only
`.temperature = 0.8` above keeps `Config::sampling.max_tokens` (and any `top_p` or
`seed`) on both Anthropic and OpenAI-compatible servers.

These tools take the place of `harness.tools()`, so add a tool that every character
needs to each registry. Names are unique within one registry only, so each merchant
can have its own `sell`, bound to its own object. An empty registry,
`harnesscpp::ToolRegistry{}`, offers no tools.

Keep a character's object and its conversation side by side. The conversation shares
ownership of the object through its tools, so an object that also owned the
conversation would never be destroyed.

Change any of these settings through `conversation.config()`. The next `send()` uses
the new values, and a turn that is already running keeps the old ones.

```cpp
conversation.config().system_prompt = "You are Mira. The shop is closed.";
```

`send()` fails with `invalid_argument` when the model is empty or the server's
dialect does not accept the sampling values.

## Limit the history

A conversation grows with every turn. Long histories make replies slower and more
expensive, and `send()` fails once `ResourceLimits::max_conversation_bytes` is
reached. Drop the oldest turns before that:

```cpp
if (conversation.turn_count() > 40) {
  conversation.keep_last_turns(20);
}
```

A turn goes as a whole, with its tool calls and their results. The system prompt
stays. Drop many turns now and then rather than one before every `send()`, because
servers can reuse the start of a prompt only while it does not change.

To keep to a size instead, halve the history until it fits:

```cpp
while (conversation.payload_bytes() > 100'000 && conversation.turn_count() > 1) {
  conversation.keep_last_turns(conversation.turn_count() / 2);
}
```

## Handle errors

Everything that can fail returns `harnesscpp::Result<T>`, a
`std::expected<T, harnesscpp::Error>`. A turn that fails after `send()` accepted it
reports through `on_finished`.

```cpp
if (!reply) {
  const auto& error = reply.error();
  std::cerr << harnesscpp::describe(error) << '\n';
  if (error.category == harnesscpp::ErrorCategory::rate_limit) {
    // Let the user know when to retry.
  }
}
```

`describe()` puts what is known in one line for your log:

```text
protocol: provider rejected the request (HTTP 404, openai:not_found_error, request req_1): model "x" not found
```

The text after the parentheses is `error.provider_message`, the provider's own
explanation. It can quote parts of your request, so keep it out of your users' view and
out of prompts. harness-cpp replaces your API key in it with `[redacted]`.

harness-cpp already retries network failures, rate limits, and server errors, until the
first output arrives. It waits for as long as the server asks. If that does not fit in
`retry.max_elapsed` (30 seconds by default), the turn fails at once, and
`error.retry_after` holds the delay. [error.hpp](../include/harnesscpp/error.hpp) lists
the categories.

A model or its provider can refuse a request. The turn then fails with `refused`, and
the conversation stays as it was before the turn, even if `on_text_delta` already
delivered some text. Sending the same request again is unlikely to help.

In `on_tool_call`, inspect `call.error->tool_stage` when `call.error` is present.
`schemacpp::ErrorStage::arguments` identifies bad arguments.
A handler or supplier can also report issues about its own data. Keep these
diagnostics on the host. A tool that throws a `std::exception` reports
`schemacpp::ErrorStage::exception` with the exception's text in `message`, and the
model reads only a fixed error. Use `schemacpp::json_pointer(issue.path)` to locate a
field, `issue.unknown_key` for an unexpected name, and `issue.from_default`
to identify an initializer. `issues_truncated` signals additional problems.
Parser errors can include `json_location` with a zero-based byte offset and
one-based line and column.

A reply can be cut short by `sampling.max_tokens`. If it is plain text, the turn
succeeds with `finish_reason == harnesscpp::FinishReason::length`. If the cut leaves
nothing to use, such as half a tool call, the turn fails with `resource_limit`. The
limit includes the model's reasoning, so a reasoning model can reach it before it
writes anything. Raise `sampling.max_tokens` in that case.

## Save a conversation

```cpp
const auto saved = conversation.to_json();
if (!saved) {
  std::cerr << harnesscpp::describe(saved.error()) << '\n';
  return 1;
}

auto restored = harnesscpp::Conversation::from_json(*saved);
if (!restored) {
  std::cerr << harnesscpp::describe(restored.error()) << '\n';
  return 1;
}
```

The document holds the system prompt and the committed messages.
`conversation.messages()` reads them directly. The model, sampling and tools are
your application's settings, so they are not saved. Set them again through
`restored->config()`.

## Test without a model

`harnesscpp::testing` is a scripted HTTP server on 127.0.0.1. Point a Harness at it, and
your test runs all of harness-cpp with canned replies:

```cmake
find_package(harness-cpp CONFIG REQUIRED COMPONENTS testing) # not needed with FetchContent
target_link_libraries(app_tests PRIVATE harness-cpp::harness-cpp harness-cpp::testing)
```

```cpp
#include <harnesscpp/testing/scripted_server.hpp>
#include <harnesscpp/testing/streams.hpp>

auto server = harnesscpp::testing::ScriptedServer::create();
if (!server) {
  std::cerr << harnesscpp::describe(server.error()) << '\n';
  return 1;
}

const std::string text = "No umbrella needed.";
const auto stream = harnesscpp::testing::anthropic_text_stream(text);
harnesscpp::testing::ScriptedResponse response;
response.body_chunks.push_back(stream);
server->enqueue(std::move(response));

harnesscpp::Config config{
    .base_url = server->url(),
    .api_key = "test-key",
    .model = "test-model",
};
auto harness = harnesscpp::Harness::create(config);
```

`server->requests()` returns what harness-cpp sent.

Set `response.hold` to keep a turn in flight until your test calls `server->release()`.
If several turns run at once, their requests arrive in no fixed order. Set
`response.match` to text from one request, such as its user message, and only that
request gets the response. `server->release("that text")` then continues only that turn.

[testing_scripted.cpp](../examples/testing_scripted.cpp) is a whole test with a
tool call.
