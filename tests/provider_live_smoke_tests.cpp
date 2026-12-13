#include "sys.h"
#include "tests/support/test_harness.h"
#include "ava/http/curl_transport.h"
#include "ava/process/scope.h"
#include "ava/process/supervisor.h"
#include "ava/agent/assistant_turn.h"
#include "ava/provider/registry.h"
#include "ava/core/string_utils.h"

#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr char kSmokeAnswer[] = "ava-live-smoke";

bool env_enabled(std::string_view name)
{
  auto const* value = std::getenv(std::string(name).c_str());
  if (value == nullptr)
    return false;
  std::string_view const text(value);
  return text == "1" || text == "true" || text == "TRUE" || text == "yes" || text == "on";
}

std::optional<std::string> env_value(std::string_view name)
{
  auto const* value = std::getenv(std::string(name).c_str());
  if (value == nullptr || std::string_view(value).empty())
    return std::nullopt;
  return std::string(value);
}

std::string env_or(std::string_view name, std::string fallback)
{
  if (auto value = env_value(name))
    return *value;
  return fallback;
}

struct LiveSmokeCase
{
  std::string provider_id;
  std::string model_id;
  std::string access_token;
  std::string credential_type = "api_key";
  std::string label;
};

std::vector<LiveSmokeCase> configured_live_smokes()
{
  std::vector<LiveSmokeCase> cases;
  if (auto token = env_value("OPENAI_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "openai",
                                  .model_id = env_or("AVA_LIVE_OPENAI_MODEL", "gpt-4.1-mini"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "OpenAI"});
  }
  if (auto token = env_value("ANTHROPIC_OAUTH_TOKEN"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "anthropic",
                                  .model_id = env_or("AVA_LIVE_ANTHROPIC_MODEL", "claude-sonnet-4-5"),
                                  .access_token = *token,
                                  .credential_type = "oauth",
                                  .label = "Anthropic OAuth"});
  }
  else if (auto token = env_value("ANTHROPIC_AUTH_TOKEN"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "anthropic",
                                  .model_id = env_or("AVA_LIVE_ANTHROPIC_MODEL", "claude-sonnet-4-5"),
                                  .access_token = *token,
                                  .credential_type = "oauth",
                                  .label = "Anthropic Auth token"});
  }
  else if (auto token = env_value("ANTHROPIC_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "anthropic",
                                  .model_id = env_or("AVA_LIVE_ANTHROPIC_MODEL", "claude-sonnet-4-5"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "Anthropic API key"});
  }
  if (auto token = env_value("DEEPSEEK_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "deepseek",
                                  .model_id = env_or("AVA_LIVE_DEEPSEEK_MODEL", "deepseek-v4-flash"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "DeepSeek"});
  }
  if (auto token = env_value("GEMINI_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "gemini",
                                  .model_id = env_or("AVA_LIVE_GEMINI_MODEL", "gemini-2.5-pro"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "Gemini"});
  }
  if (auto token = env_value("KIMI_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "kimi",
                                  .model_id = env_or("AVA_LIVE_KIMI_MODEL", "kimi-k2-thinking"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "Kimi"});
  }
  if (auto token = env_value("MOONSHOT_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "moonshot",
                                  .model_id = env_or("AVA_LIVE_MOONSHOT_MODEL", "kimi-k2.6"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "Moonshot"});
  }
  if (auto token = env_value("OPENROUTER_API_KEY"))
  {
    cases.push_back(LiveSmokeCase{.provider_id = "openrouter",
                                  .model_id = env_or("AVA_LIVE_OPENROUTER_MODEL", "moonshotai/kimi-k2.6"),
                                  .access_token = *token,
                                  .credential_type = "api_key",
                                  .label = "OpenRouter"});
  }
  return cases;
}

 // Return only fixed diagnostics: do not log provider payloads, even on failure.
std::optional<std::string_view> smoke_response_problem(ava::provider::Provider const& provider, ava::http::HttpResponse const& response)
{
  auto const events = provider.parse_response(response, false);
  if (!events)
    return "response could not be parsed";
  auto const turn = ava::agent::parse_assistant_turn(*events, {});
  if (!turn)
    return "response did not form a valid assistant turn";
  if (turn->finish_reason != ava::provider::ProviderFinishReason::Completed)
    return "assistant turn did not finish successfully";
  if (!turn->tool_calls.empty())
    return "assistant turn unexpectedly called a tool";
  if (ava::core::trim_view(turn->text) != kSmokeAnswer)
    return "assistant answer did not match the smoke marker";
  return std::nullopt;
}

void run_live_smoke_case(ava::provider::ProviderRegistry& registry, ava::http::Transport& transport, LiveSmokeCase const& smoke)
{
  auto provider = registry.create(smoke.provider_id);
  expect(provider.has_value() && *provider, smoke.label + " live smoke provider is registered");
  if (!provider || !*provider)
    return;

  auto request = (*provider)->build_request(
      ava::provider::ProviderRequest{.provider_id = smoke.provider_id,
                                     .model_id = smoke.model_id,
                                     .system_prompt = "You are a live smoke test endpoint verifier.",
                                     .messages = {ava::provider::ChatMessage{.role = "user", .content = std::string("Reply with exactly: ") + kSmokeAnswer}},
                                     .tools_json = {},
                                     .stream = false,
                                     .max_output_tokens = 512},
      ava::provider::ProviderAuthContext{.access_token = smoke.access_token, .credential_type = smoke.credential_type, .account_id = {}});
  expect(request.has_value(), smoke.label + " live smoke request builds");
  if (!request)
    return;

  auto response = transport.send(*request, [] { return false; });
  expect(response.has_value(), smoke.label + " live smoke transport returns a response");
  if (!response)
    return;

  auto const problem = smoke_response_problem(**provider, *response);
  expect(!problem, smoke.label + " live smoke: " + std::string(problem.value_or("completed with the requested answer")));
}

}  // namespace

void run_provider_smoke_boundary_tests()
{
  auto registry = ava::provider::builtin_provider_registry();
  auto gemini = registry.create("gemini");
  if (!ava::tests::require(gemini && *gemini, "create the builtin Gemini provider for offline smoke response fixtures"))
    return;

  struct Fixture
  {
    char const* label;
    char const* body;
    bool accepted;
  };
  constexpr Fixture fixtures[] = {
      {"completed visible answer after reasoning",
       R"({"candidates":[{"content":{"parts":[{"text":"internal","thought":true},{"text":" ava-live-smoke\n"}]},"finishReason":"STOP"}]})", true},
      {"extra answer text", R"({"candidates":[{"content":{"parts":[{"text":"Here is ava-live-smoke"}]},"finishReason":"STOP"}]})", false},
      {"marker only in reasoning", R"({"candidates":[{"content":{"parts":[{"text":"ava-live-smoke","thought":true}]},"finishReason":"STOP"}]})", false},
      {"refusal despite visible marker", R"({"candidates":[{"content":{"parts":[{"text":"ava-live-smoke"}]},"finishReason":"SAFETY"}]})", false},
      {"missing finish reason", R"({"candidates":[{"content":{"parts":[{"text":"ava-live-smoke"}]}}]})", false},
      {"truncated despite visible marker", R"({"candidates":[{"content":{"parts":[{"text":"ava-live-smoke"}]},"finishReason":"MAX_TOKENS"}]})", false},
      {"answer with unrequested tool call",
       R"({"candidates":[{"content":{"parts":[{"text":"ava-live-smoke"},{"functionCall":{"id":"call_1","name":"read_file","args":{"path":"README.md"}}}]},"finishReason":"STOP"}]})",
       false},
  };
  for (auto const& fixture : fixtures)
  {
    auto const problem = smoke_response_problem(**gemini, {.status_code = 200, .headers = {}, .body = fixture.body});
    bool const accepted = !problem;
    expect(accepted == fixture.accepted, std::string("Gemini buffered smoke: ") + fixture.label + ": " + std::string(problem.value_or("accepted")));
  }
}

void run_provider_live_smoke_tests()
{
  if (!env_enabled("AVA_LIVE_PROVIDER_SMOKE"))
  {
    ava::tests::request_skip("set AVA_LIVE_PROVIDER_SMOKE=1 and provider credentials to run");
    return;
  }

  auto cases = configured_live_smokes();
  if (cases.empty())
  {
    ava::tests::request_skip("no supported provider credential environment variables are set");
    return;
  }

  auto registry = ava::provider::builtin_provider_registry();
  auto supervisor = std::make_shared<ava::process::Supervisor>();
  auto process_scope = ava::process::ProcessScopeV1::application(supervisor);
  expect(static_cast<bool>(process_scope), "live smoke creates explicit curl process authority");
  if (!process_scope)
    return;
  ava::http::CurlCliTransport transport(*process_scope);
  for (auto const& smoke : cases)
  {
    run_live_smoke_case(registry, transport, smoke);
  }
}
