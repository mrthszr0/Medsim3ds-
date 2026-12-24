#pragma once

#include "../core/sim_models.hpp"

#include <cstdint>
#include <string>

namespace medsim3ds {
namespace net {

enum class ReqKind : uint8_t {
    None = 0,
    TestPing,
    OpenWorldAction,
    GenerateCase,
    DebriefEval
};

struct GeminiResult {
    bool        ok        = false;
    long        http_code = 0;
    std::string text;       // Extracted candidate text (JSON payload)
    std::string error_msg;  // Clean Turkish user-facing error message
};

void init();
void exit();
bool is_network_ready() noexcept;

bool is_busy() noexcept;
ReqKind active_kind() noexcept;

bool start_async(
    ReqKind kind,
    const std::string& api_key,
    const std::string& model_name,
    const std::string& system_prompt,
    const std::string& user_prompt,
    bool ssl_verify,
    int max_tokens = 1400
);

bool poll_result(ReqKind& out_kind, GeminiResult& out_res);

GeminiResult call_gemini_sync(
    const std::string& api_key,
    const std::string& model_name,
    const std::string& system_prompt,
    const std::string& user_prompt,
    bool ssl_verify,
    int max_tokens = 1400
);

// Exposed HTTP/1.1 response & chunked transfer decoder (unit-tested!)
bool parse_http_response(const std::string& raw_http, long& out_status, std::string& out_body, std::string& out_err);

inline const char* choose_model(ApiProfile prof, bool heavy_task) noexcept {
    if (prof == ApiProfile::FullPro)   return "gemini-2.5-pro";
    if (prof == ApiProfile::FullFlash) return "gemini-2.5-flash";
    return heavy_task ? "gemini-2.5-pro" : "gemini-2.5-flash";
}

#ifndef __3DS__
using MockHandler = GeminiResult(*)(const std::string& model, const std::string& sys, const std::string& usr);
void set_host_mock(MockHandler fn);
#endif

} // namespace net
} // namespace medsim3ds
