// redact_secrets and ErrorFrame redaction: the cases of Python's test_redaction.py.
#include <boost/test/unit_test.hpp>

#include "pipecat/frames/frames.hpp"
#include "pipecat/utils/security/redaction.hpp"

using namespace pipecat;

namespace {

using Cases = std::vector<std::pair<std::string, std::string>>;

void check(const Cases& cases) {
  for (auto& [text, expected] : cases) BOOST_TEST(redact_secrets(text) == expected, "input: " << text);
}

void unchanged(const std::vector<std::string>& messages) {
  for (auto& m : messages) BOOST_TEST(redact_secrets(m) == m, "input: " << m);
}

std::string rep(const std::string& s, int n) {
  std::string out;
  for (int i = 0; i < n; ++i) out += s;
  return out;
}

}  // namespace

BOOST_AUTO_TEST_SUITE(redaction)

BOOST_AUTO_TEST_CASE(pairs_in_headers_urls_and_prose) {
  check({
      {"Sarvam API error: headers: {'api-subscription-key': 'sk_live_abc123', 'User-Agent': 'sarvamai/0.1.28'}, "
       "status_code: 429",
       "Sarvam API error: headers: {'api-subscription-key': '[REDACTED]', 'User-Agent': 'sarvamai/0.1.28'}, "
       "status_code: 429"},
      {"Timed out fetching file from URL: 'https://bucket.s3.amazonaws.com/doc.pdf"
       "?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=AKIAEXAMPLE%2F20261014"
       "&X-Amz-Signature=deadbeef&X-Amz-Security-Token=FQoGZXIvYXdz'",
       "Timed out fetching file from URL: 'https://bucket.s3.amazonaws.com/doc.pdf"
       "?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=[REDACTED]"
       "&X-Amz-Signature=[REDACTED]&X-Amz-Security-Token=[REDACTED]'"},
      {"wss://api.example.com/ws?api_key=SECRET&version=v1 isn't a valid URI",
       "wss://api.example.com/ws?api_key=[REDACTED]&version=v1 isn't a valid URI"},
      {"Authorization: Bearer abc123", "Authorization: Bearer [REDACTED]"},
      {"apiKey=foo, accessToken: bar", "apiKey=[REDACTED], accessToken: [REDACTED]"},
      {"apiKey := abc123, 'secret' => 'def456', creds=ghi789",
       "apiKey := [REDACTED], 'secret' => '[REDACTED]', creds=[REDACTED]"},
      {"Authorization: AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20261014/us-east-1/s3/aws4_request, "
       "SignedHeaders=host, Signature=fe5f80f77d5fa3be",
       "Authorization: AWS4-HMAC-SHA256 [REDACTED], SignedHeaders=host, Signature=[REDACTED]"},
      {"PGMQueue(host='db', password='hunter2...", "PGMQueue(host='db', password='[REDACTED]"},
      {"https://example.googleapis.com/upload/files?upload_id=ABC123",
       "https://example.googleapis.com/upload/files?upload_id=[REDACTED]"},
      {"a:b:c:https://x/p?token=abc&n=1", "a:b:c:https://x/p?token=[REDACTED]&n=1"},
  });
}

BOOST_AUTO_TEST_CASE(url_passwords_and_known_token_formats) {
  check({
      {"Could not connect to redis://default:hunter2@redis:6379/0",
       "Could not connect to redis://default:[REDACTED]@redis:6379/0"},
      {"rejected sk-ant-api03-AAAAAAAAAAAAAAAAAAAAAAAA for AKIAIOSFODNN7EXAMPLE joining "
       "https://acme.daily.co/room?t=eyJhbGciOiJIUzI1NiJ9.eyJyIjoicm9vbSJ9.c2lnbmF0dXJl",
       "rejected [REDACTED] for [REDACTED] joining https://acme.daily.co/room?t=[REDACTED]"},
      {"posting to https://hooks.slack.com/services/" + rep("a", 44),
       "posting to https://hooks.slack.com/services/[REDACTED]"},
  });
  for (auto& token : std::vector<std::string>{
           "sk-proj-" + rep("a", 74) + "T3BlbkFJ" + rep("b", 74), "ABIA" + rep("A", 16),
           "ABSK" + rep("a", 120) + "==", "bedrock-api-key-YmVkcm9jay5hbWF6b25hd3MuY29t" + rep("a", 40),
           "AIza" + rep("a", 35), "github_pat_" + rep("a", 82), "xapp-1-A0123456789-0123456789012-" + rep("a", 64),
           "hf_" + rep("a", 34), "pplx-" + rep("a", 48), "SK" + rep("0", 32),
           "eyJhbGciOiJub25lIn0.eyJzdWIiOiIxMjM0NSJ9."})
    BOOST_TEST(redact_secrets("failed with " + token + " here") == "failed with [REDACTED] here", "token: " << token);
  const std::string pem = "-----BEGIN PRIVATE KEY-----\nMIIEvQIBADANBgkqhkiG9w0B\n-----END PRIVATE KEY-----";
  BOOST_TEST(redact_secrets("{\"private_key\": \"" + pem + "\", \"client_email\": \"svc@x\"}") ==
             "{\"private_key\": \"[REDACTED]\", \"client_email\": \"svc@x\"}");
}

BOOST_AUTO_TEST_CASE(text_without_credentials_is_left_as_written) {
  unchanged({"wss://api.elevenlabs.io/v1/speech-to-text?model_id=scribe&keyterms=pipecat",
             "Error code: 400 - {'error': {'message': 'max_tokens: 100 is too low'}}",
             R"(Cartesia API error (status 400): {"error": "bad voice", "voice_id": "abc"})",
             "Error: timeout at 12:30", "", "KeyError: 'audio_content'", "InvalidTokenError: signature has expired",
             "ExpiredSignatureError: Signature has expired", "TokenExpiredError: jwt expired",
             "NoCredentialsError: Unable to locate credentials",
             "jwt.exceptions.ExpiredSignatureError: Signature has expired", "jwt.exceptions.InvalidTokenError: bad",
             "SomeWarning: a warning", rep("a:", 5000) + "z"});
  auto once = redact_secrets("Failed to fetch file from URL 'https://x/a?sig=abc&se=2026': 403, "
                             "url='https://x/a?sig=abc&se=2026' Authorization: Bearer abc");
  BOOST_TEST(redact_secrets(once) == once);
}

BOOST_AUTO_TEST_CASE(exception_names_and_chained_pairs) {
  check({{"KeyError: 'k' api_key=abc123", "KeyError: 'k' api_key=[REDACTED]"},
         {"AuthError: Bearer abc123", "AuthError: Bearer [REDACTED]"},
         {"TokenError: Basic dXNlcjpwYXNz", "TokenError: Basic [REDACTED]"},
         {"credentials_error: hunter2", "credentials_error: [REDACTED]"},
         {"secret_warning: hunter2", "secret_warning: [REDACTED]"},
         {"X-Auth-Error: xyz789", "X-Auth-Error: [REDACTED]"},
         {"{'api_key_error': 'abc'}", "{'api_key_error': '[REDACTED]'}"},
         {"'TokenError': 'abc'", "'TokenError': '[REDACTED]'"},
         {"\"TokenError\": \"abc\"", "\"TokenError\": \"[REDACTED]\""},
         {"TokenError=abc", "TokenError=[REDACTED]"},
         {"ValueError: Authorization: Bearer abc123", "ValueError: Authorization: Bearer [REDACTED]"},
         {"Unknown error occurred: api_key: abc123", "Unknown error occurred: api_key: [REDACTED]"},
         {"error: api_key = abc123", "error: api_key = [REDACTED]"},
         {"X: 'Authorization': 'Bearer abc123'", "X: 'Authorization': '[REDACTED]'"},
         {"KeyError: api_key: abc123", "KeyError: api_key: [REDACTED]"},
         {"api_key: token: abc123", "api_key: token: [REDACTED]"},
         {"error: headers=Authorization: Bearer abc123", "error: headers=Authorization: Bearer [REDACTED]"},
         {"error: c=token: abc123", "error: c=token: [REDACTED]"},
         {"a:b:token: abc123", "a:b:token: [REDACTED]"},
         {"token: abc: def", "token: [REDACTED] def"},
         {"password: token:", "password: [REDACTED]"}});
}

BOOST_AUTO_TEST_CASE(long_chains_do_not_exhaust_the_stack) {
  BOOST_TEST(redact_secrets(rep("a:", 5000) + "token=hunter2").find("hunter2") == std::string::npos);
  auto result = redact_secrets(rep("a: ", 5001) + "password: hunter2");
  BOOST_TEST(result.ends_with("password: [REDACTED]"));
}

BOOST_AUTO_TEST_CASE(a_prefix_does_not_change_what_a_message_masks) {
  for (std::string prefix : {"Unknown error occurred: ", "Error: ", "Deepgram error: ", "a:b:"})
    for (std::string message :
         {"api_key: abc123", "Authorization: Bearer abc123", "'token': 'abc123'",
          "headers=Authorization: Bearer abc123", "url=https://x/p?token=abc123&n=1", "KeyError: 'audio_content'",
          "InvalidSignature: Signature verification failed"})
      BOOST_TEST(redact_secrets(prefix + message) == prefix + redact_secrets(message), prefix << message);
}

BOOST_AUTO_TEST_CASE(an_error_frame_masks_the_credentials_its_message_quotes) {
  ErrorFrame frame("Sarvam API error: headers: {'api-subscription-key': 'k'}");
  BOOST_TEST(frame.error == "Sarvam API error: headers: {'api-subscription-key': '[REDACTED]'}");
  FatalErrorFrame fatal("failed: api_key=abc");
  BOOST_TEST(fatal.error == "failed: api_key=[REDACTED]");
  BOOST_TEST(ErrorFrame(rep("a:", 5000) + "a").error.size() == 10001);
}

BOOST_AUTO_TEST_SUITE_END()
