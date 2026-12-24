#include "gemini_client.hpp"
#include "../core/json_util.hpp"
#include "../core/utf8_sanitize.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#ifdef __3DS__
#include <3ds.h>
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <malloc.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

extern "C" int mbedtls_hardware_poll(void* /*data*/, unsigned char* output, size_t len, size_t* olen) {
    if (!output || !olen) return -1;
    // Try 3DS hardware CSPRNG first (ps:ps service)
    if (R_SUCCEEDED(PS_GenerateRandomBytes(output, len))) {
        *olen = len;
        return 0;
    }
    // Guaranteed deterministic-free tick+time fallback if psInit unavailable
    u64 seed = svcGetSystemTick() ^ (osGetTime() * 6364136223846793005ULL);
    for (size_t i = 0; i < len; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        seed ^= svcGetSystemTick();
        output[i] = static_cast<unsigned char>(seed & 0xFFu);
    }
    *olen = len;
    return 0;
}
#endif

namespace medsim3ds {
namespace net {

namespace {

constexpr size_t kSocBufSize   = 0x100000u; // 1 MB aligned socket buffer
constexpr size_t kMaxRespBytes = 131072u;   // 128 KB safety cap for Old 3DS RAM

bool g_net_ready = false;

struct JobPacket {
    ReqKind     kind       = ReqKind::None;
    std::string api_key;
    std::string model;
    std::string sys_prompt;
    std::string usr_prompt;
    bool        ssl_verify = true;
    int         max_tokens = 1400;
};

#ifdef __3DS__
u32*         g_soc_buf   = nullptr;
bool         g_ps_ready  = false;
LightLock    g_lock{};
Thread       g_worker    = nullptr;
bool         g_busy      = false;
bool         g_has_res   = false;
ReqKind      g_active_k  = ReqKind::None;
ReqKind      g_done_k    = ReqKind::None;
GeminiResult g_res{};
JobPacket    g_job{};

struct BioCtx {
    int fd         = -1;
    int timeout_ms = 30000;
};

int bio_send(void* ctx_p, const unsigned char* buf, size_t len) {
    auto* c = static_cast<BioCtx*>(ctx_p);
    if (!c || c->fd < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    struct pollfd pfd{};
    pfd.fd     = c->fd;
    pfd.events = POLLOUT;
    int pr = poll(&pfd, 1, c->timeout_ms);
    if (pr == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (pr < 0)  return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    ssize_t n = send(c->fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_WRITE;
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return static_cast<int>(n);
}

int bio_recv(void* ctx_p, unsigned char* buf, size_t len) {
    auto* c = static_cast<BioCtx*>(ctx_p);
    if (!c || c->fd < 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    struct pollfd pfd{};
    pfd.fd     = c->fd;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, c->timeout_ms);
    if (pr == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (pr < 0)  return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
    return static_cast<int>(n); // 0 = clean EOF
}

int connect_tcp_with_timeout(const char* host, const char* port, int timeout_ms) {
    struct addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;

    int fd = -1;
    for (struct addrinfo* p = res; p != nullptr; p = p->ai_next) {
        int s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s < 0) continue;
        int flags = fcntl(s, F_GETFL, 0);
        if (flags >= 0) fcntl(s, F_SETFL, flags | O_NONBLOCK);

        int rc = connect(s, p->ai_addr, p->ai_addrlen);
        if (rc == 0) {
            fd = s;
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd{};
            pfd.fd     = s;
            pfd.events = POLLOUT;
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    fd = s;
                    break;
                }
            }
        }
        close(s);
    }
    freeaddrinfo(res);
    return fd;
}

void worker_entry(void* /*arg*/) {
    JobPacket local{};
    LightLock_Lock(&g_lock);
    local = g_job;
    LightLock_Unlock(&g_lock);

    GeminiResult res = call_gemini_sync(local.api_key, local.model, local.sys_prompt,
                                        local.usr_prompt, local.ssl_verify, local.max_tokens);

    LightLock_Lock(&g_lock);
    g_res      = res;
    g_done_k   = local.kind;
    g_has_res  = true;
    g_busy     = false;
    g_active_k = ReqKind::None;
    LightLock_Unlock(&g_lock);
}
#else
MockHandler  g_host_mock = nullptr;
bool         g_busy      = false;
bool         g_has_res   = false;
ReqKind      g_active_k  = ReqKind::None;
ReqKind      g_done_k    = ReqKind::None;
GeminiResult g_res{};
#endif

std::string build_gemini_body(const std::string& sys_prompt, const std::string& usr_prompt, int max_tokens) {
    std::ostringstream os;
    os << "{\"systemInstruction\":{\"parts\":[{\"text\":" << json::escape_str(sys_prompt) << "}]},"
       << "\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":" << json::escape_str(usr_prompt) << "}]}],"
       << "\"generationConfig\":{\"temperature\":0.65,\"maxOutputTokens\":" << max_tokens
       << ",\"responseMimeType\":\"application/json\"}}";
    return os.str();
}

std::string to_lower_copy(const std::string& s) {
    std::string o = s;
    for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

bool decode_chunked(const std::string& src, std::string& out) {
    out.clear();
    size_t pos = 0;
    const size_t n = src.size();
    while (pos < n) {
        size_t line_end = src.find("\r\n", pos);
        if (line_end == std::string::npos) break;
        std::string size_str = src.substr(pos, line_end - pos);
        // Strip optional chunk extensions (;...)
        size_t semi = size_str.find(';');
        if (semi != std::string::npos) size_str = size_str.substr(0, semi);
        char* endp = nullptr;
        unsigned long chunk_sz = std::strtoul(size_str.c_str(), &endp, 16);
        if (endp == size_str.c_str()) return false;
        pos = line_end + 2;
        if (chunk_sz == 0) return true;
        if (pos + chunk_sz > n) {
            out.append(src, pos, n - pos); // Tolerate truncated tail gracefully
            return true;
        }
        out.append(src, pos, chunk_sz);
        pos += chunk_sz;
        if (pos + 2 <= n && src[pos] == '\r' && src[pos + 1] == '\n') pos += 2;
    }
    return !out.empty();
}

bool extract_gemini_text(const std::string& raw_body, std::string& out_text, std::string& out_err) {
    json::Value root;
    if (!json::parse_object_tolerant(raw_body, root)) {
        out_err = "API yanıtı JSON olarak çözülemedi.";
        return false;
    }
    if (const json::Value* err = root.get("error")) {
        std::string msg = err->get_clean_str("message", "API hatası", 140);
        out_err = "Gemini Hata: " + msg;
        return false;
    }
    const json::Value* cands = root.get("candidates");
    if (!cands || cands->type != json::Value::Type::Array || cands->arr.empty()) {
        out_err = "Gemini boş yanıt döndürdü (güvenlik/kota filtresi).";
        return false;
    }
    const json::Value* content = cands->arr[0].get("content");
    const json::Value* parts   = content ? content->get("parts") : nullptr;
    if (!parts || parts->type != json::Value::Type::Array || parts->arr.empty()) {
        out_err = "Gemini yanıt parçası eksik.";
        return false;
    }
    std::string combined;
    for (const auto& pt : parts->arr) {
        std::string t = pt.get_str("text", "");
        if (!t.empty()) combined += t;
    }
    if (combined.empty()) {
        out_err = "Gemini metin alanı boş döndü.";
        return false;
    }
    out_text = combined;
    return true;
}

} // namespace

bool parse_http_response(const std::string& raw_http, long& out_status, std::string& out_body, std::string& out_err) {
    out_status = 0;
    out_body.clear();
    size_t sep = raw_http.find("\r\n\r\n");
    if (sep == std::string::npos) {
        out_err = "Eksik HTTP yanıtı alındı.";
        return false;
    }
    std::string hdrs = raw_http.substr(0, sep);
    std::string body = raw_http.substr(sep + 4);

    size_t sp1 = hdrs.find(' ');
    if (sp1 == std::string::npos) {
        out_err = "Geçersiz HTTP durum satırı.";
        return false;
    }
    out_status = std::strtol(hdrs.c_str() + sp1 + 1, nullptr, 10);

    std::string lhdr = to_lower_copy(hdrs);
    if (lhdr.find("transfer-encoding: chunked") != std::string::npos) {
        if (!decode_chunked(body, out_body)) {
            out_err = "Chunked HTTP yanıtı çözülemedi.";
            return false;
        }
    } else {
        out_body = std::move(body);
    }
    return true;
}

void init() {
#ifdef __3DS__
    LightLock_Init(&g_lock);
    g_ps_ready = R_SUCCEEDED(psInit());
    g_soc_buf  = static_cast<u32*>(memalign(0x1000, kSocBufSize));
    if (g_soc_buf) {
        if (R_SUCCEEDED(socInit(g_soc_buf, kSocBufSize))) {
            g_net_ready = true;
        } else {
            free(g_soc_buf);
            g_soc_buf = nullptr;
        }
    }
#else
    g_net_ready = true;
#endif
}

void exit() {
#ifdef __3DS__
    if (g_worker) {
        threadJoin(g_worker, U64_MAX);
        threadFree(g_worker);
        g_worker = nullptr;
    }
    if (g_net_ready) {
        socExit();
        g_net_ready = false;
    }
    if (g_soc_buf) {
        free(g_soc_buf);
        g_soc_buf = nullptr;
    }
    if (g_ps_ready) {
        psExit();
        g_ps_ready = false;
    }
#else
    g_net_ready = false;
#endif
}

bool is_network_ready() noexcept { return g_net_ready; }

bool is_busy() noexcept {
#ifdef __3DS__
    LightLock_Lock(&g_lock);
    bool b = g_busy;
    LightLock_Unlock(&g_lock);
    return b;
#else
    return g_busy;
#endif
}

ReqKind active_kind() noexcept {
#ifdef __3DS__
    LightLock_Lock(&g_lock);
    ReqKind k = g_active_k;
    LightLock_Unlock(&g_lock);
    return k;
#else
    return g_active_k;
#endif
}

GeminiResult call_gemini_sync(
    const std::string& api_key,
    const std::string& model_name,
    const std::string& system_prompt,
    const std::string& user_prompt,
    bool ssl_verify,
    int max_tokens
) {
    GeminiResult out{};
    if (api_key.empty()) {
        out.error_msg = "API anahtarı eksik! Ayarlar'dan veya api_key.txt ile gir.";
        return out;
    }

#ifdef __3DS__
    if (!g_net_ready) {
        out.error_msg = "3DS ağ servisi (socInit) başlatılamadı. Wi-Fi açık mı?";
        return out;
    }

    static constexpr const char* kHost = "generativelanguage.googleapis.com";
    int sock_fd = connect_tcp_with_timeout(kHost, "443", 15000);
    if (sock_fd < 0) {
        out.error_msg = "Sunucuya bağlanılamadı — 3DS Wi-Fi bağlantısını kontrol et!";
        return out;
    }

    mbedtls_ssl_context      ssl;
    mbedtls_ssl_config       conf;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_context  entropy;
    mbedtls_x509_crt         cacert;

    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_entropy_init(&entropy);
    mbedtls_x509_crt_init(&cacert);

    bool ssl_setup_ok = false;
    auto cleanup = [&]() {
        if (ssl_setup_ok) mbedtls_ssl_close_notify(&ssl);
        close(sock_fd);
        mbedtls_x509_crt_free(&cacert);
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    };

    static constexpr const unsigned char kPers[] = "MedSim3DS_TLS";
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, kPers, sizeof(kPers) - 1) != 0) {
        cleanup();
        out.error_msg = "TLS rastgele sayı üreteci (RNG) başlatılamadı.";
        return out;
    }

    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        cleanup();
        out.error_msg = "TLS yapılandırması başlatılamadı.";
        return out;
    }

    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &drbg);
    if (ssl_verify) {
        int crt_rc = mbedtls_x509_crt_parse_file(&cacert, "romfs:/certs/gts_roots.pem");
        if (crt_rc < 0) {
            cleanup();
            out.error_msg = "GTS kök sertifika dosyası okunamadı — Ayarlar'da SSL'i kapatabilirsin.";
            return out;
        }
        mbedtls_ssl_conf_ca_chain(&conf, &cacert, nullptr);
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    } else {
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_NONE);
    }

    if (mbedtls_ssl_setup(&ssl, &conf) != 0 || mbedtls_ssl_set_hostname(&ssl, kHost) != 0) {
        cleanup();
        out.error_msg = "TLS oturum/SNI kurulumu başarısız.";
        return out;
    }
    ssl_setup_ok = true;

    BioCtx bio{sock_fd, 35000};
    mbedtls_ssl_set_bio(&ssl, &bio, bio_send, bio_recv, nullptr);

    int hrc = 0;
    while ((hrc = mbedtls_ssl_handshake(&ssl)) != 0) {
        if (hrc != MBEDTLS_ERR_SSL_WANT_READ && hrc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            cleanup();
            if (hrc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
                out.error_msg = "TLS sertifika doğrulaması başarısız! Ayarlar'dan SSL'i kapatıp dene.";
            } else if (hrc == MBEDTLS_ERR_SSL_TIMEOUT) {
                out.error_msg = "TLS el sıkışma zaman aşımına uğradı. Wi-Fi sinyalini kontrol et!";
            } else {
                char eb[88];
                std::snprintf(eb, sizeof(eb), "TLS bağlantı hatası (-0x%04X). Tekrar dene.", static_cast<unsigned>(-hrc));
                out.error_msg = eb;
            }
            return out;
        }
    }

    // Build and write HTTP/1.1 POST request
    std::string body = build_gemini_body(system_prompt, user_prompt, max_tokens);
    std::ostringstream req;
    req << "POST /v1beta/models/" << model_name << ":generateContent?key=" << api_key << " HTTP/1.1\r\n"
        << "Host: " << kHost << "\r\n"
        << "User-Agent: MedSim3DS/1.2\r\n"
        << "Content-Type: application/json; charset=utf-8\r\n"
        << "Accept-Encoding: identity\r\n"
        << "Connection: close\r\n"
        << "Content-Length: " << body.size() << "\r\n\r\n"
        << body;
    std::string wire = req.str();

    size_t sent = 0;
    while (sent < wire.size()) {
        int wr = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(wire.data() + sent), wire.size() - sent);
        if (wr > 0) {
            sent += static_cast<size_t>(wr);
        } else if (wr != MBEDTLS_ERR_SSL_WANT_READ && wr != MBEDTLS_ERR_SSL_WANT_WRITE) {
            cleanup();
            out.error_msg = "İstek gönderilirken bağlantı kesildi. Tekrar dene!";
            return out;
        }
    }

    // Read complete HTTP response until server closes connection
    std::string raw_resp;
    raw_resp.reserve(8192);
    unsigned char rbuf[2048];
    for (;;) {
        int rd = mbedtls_ssl_read(&ssl, rbuf, sizeof(rbuf));
        if (rd > 0) {
            size_t take = std::min(static_cast<size_t>(rd), kMaxRespBytes - raw_resp.size());
            raw_resp.append(reinterpret_cast<const char*>(rbuf), take);
            if (raw_resp.size() >= kMaxRespBytes) break;
        } else if (rd == 0 || rd == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            break;
        } else if (rd == MBEDTLS_ERR_SSL_WANT_READ || rd == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        } else {
            if (raw_resp.empty()) {
                cleanup();
                out.error_msg = (rd == MBEDTLS_ERR_SSL_TIMEOUT)
                    ? "Gemini yanıt süresi doldu (zaman aşımı). Tekrar dene!"
                    : "Yanıt okunurken bağlantı koptu.";
                return out;
            }
            break;
        }
    }

    cleanup();

    std::string resp_body;
    if (!parse_http_response(raw_resp, out.http_code, resp_body, out.error_msg)) {
        return out;
    }

    if (out.http_code == 400) { out.error_msg = "HTTP 400: Geçersiz istek veya API anahtarı biçimi."; return out; }
    if (out.http_code == 401 || out.http_code == 403) { out.error_msg = "HTTP 401/403: Gemini API anahtarı geçersiz veya yetkisiz!"; return out; }
    if (out.http_code == 404) { out.error_msg = "HTTP 404: Seçili Gemini modeli bulunamadı (Flash/Pro değiştir)."; return out; }
    if (out.http_code == 429) { out.error_msg = "HTTP 429: API kota/hız limiti aşıldı. 10 sn bekle!"; return out; }
    if (out.http_code >= 500) { out.error_msg = "HTTP 5xx: Google Gemini sunucusu geçici meşgul."; return out; }

    if (extract_gemini_text(resp_body, out.text, out.error_msg)) {
        out.ok = true;
    }
    return out;
#else
    (void)ssl_verify;
    (void)max_tokens;
    std::string body = build_gemini_body(system_prompt, user_prompt, max_tokens);
    (void)body;
    if (g_host_mock) {
        GeminiResult mr = g_host_mock(model_name, system_prompt, user_prompt);
        if (mr.ok && !mr.text.empty()) {
            std::string unwrapped, err;
            if (mr.text.find("\"candidates\"") != std::string::npos) {
                if (extract_gemini_text(mr.text, unwrapped, err)) mr.text = unwrapped;
                else { mr.ok = false; mr.error_msg = err; }
            }
        }
        return mr;
    }
    out.error_msg = "Host test ortamında mock işleyici atanmadı.";
    return out;
#endif
}

bool start_async(
    ReqKind kind,
    const std::string& api_key,
    const std::string& model_name,
    const std::string& system_prompt,
    const std::string& user_prompt,
    bool ssl_verify,
    int max_tokens
) {
#ifdef __3DS__
    LightLock_Lock(&g_lock);
    if (g_busy) { LightLock_Unlock(&g_lock); return false; }
    if (g_worker) {
        threadJoin(g_worker, U64_MAX);
        threadFree(g_worker);
        g_worker = nullptr;
    }
    g_job      = JobPacket{kind, api_key, model_name, system_prompt, user_prompt, ssl_verify, max_tokens};
    g_busy     = true;
    g_has_res  = false;
    g_active_k = kind;
    LightLock_Unlock(&g_lock);

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    g_worker = threadCreate(worker_entry, nullptr, 96 * 1024, prio - 1, -2, false);
    if (!g_worker) {
        LightLock_Lock(&g_lock);
        g_busy     = false;
        g_active_k = ReqKind::None;
        g_res      = GeminiResult{false, 0, "", "Arka plan iş parçacığı başlatılamadı."};
        g_done_k   = kind;
        g_has_res  = true;
        LightLock_Unlock(&g_lock);
        return false;
    }
    return true;
#else
    if (g_busy) return false;
    g_busy     = true;
    g_active_k = kind;
    g_res      = call_gemini_sync(api_key, model_name, system_prompt, user_prompt, ssl_verify, max_tokens);
    g_done_k   = kind;
    g_has_res  = true;
    g_busy     = false;
    g_active_k = ReqKind::None;
    return true;
#endif
}

bool poll_result(ReqKind& out_kind, GeminiResult& out_res) {
#ifdef __3DS__
    LightLock_Lock(&g_lock);
    if (!g_has_res) { LightLock_Unlock(&g_lock); return false; }
    out_kind  = g_done_k;
    out_res   = g_res;
    g_has_res = false;
    LightLock_Unlock(&g_lock);
    return true;
#else
    if (!g_has_res) return false;
    out_kind  = g_done_k;
    out_res   = g_res;
    g_has_res = false;
    return true;
#endif
}

#ifndef __3DS__
void set_host_mock(MockHandler fn) { g_host_mock = fn; }
#endif

} // namespace net
} // namespace medsim3ds
