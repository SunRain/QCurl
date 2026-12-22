#include "cli_parse.h"

#include <chrono>
#include <cstdint>
#include <curl/curl.h>
#include <curl/websockets.h>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

enum class WsEventType {
    Text,
    Binary,
    Ping,
    Pong,
    Close,
};

struct WsEvent
{
    WsEventType type;
    std::vector<std::uint8_t> payload;
    std::string kind = "receive";
};

std::string toEventName(WsEventType type)
{
    switch (type) {
        case WsEventType::Text:
            return "TEXT";
        case WsEventType::Binary:
            return "BINARY";
        case WsEventType::Ping:
            return "PING";
        case WsEventType::Pong:
            return "PONG";
        case WsEventType::Close:
            return "CLOSE";
    }
    return "UNKNOWN";
}

std::string hexEncode(const std::vector<std::uint8_t> &data)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (std::uint8_t b : data) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

class EventRecorder
{
public:
    explicit EventRecorder(const std::string &path)
        : m_output(path, std::ios::binary | std::ios::trunc)
    {}

    bool isOpen() const { return m_output.is_open(); }

    bool record(WsEvent event)
    {
        m_output << "{\"kind\":\"" << event.kind << "\",\"opcode\":\"" << toEventName(event.type)
                 << "\",\"length\":" << event.payload.size() << ",\"payload_hex\":\""
                 << hexEncode(event.payload) << "\",\"sequence\":" << m_sequence + 1
                 << ",\"direction\":\"libcurl\"}\n";
        m_output.flush();
        if (!m_output.good()) {
            return false;
        }
        ++m_sequence;
        return true;
    }

private:
    std::ofstream m_output;
    std::size_t m_sequence = 0;
};

struct BufferedMessage
{
    unsigned int flags = 0;
    std::vector<std::uint8_t> data;
};

std::optional<WsEventType> eventTypeFromFlags(unsigned int flags)
{
    if (flags & CURLWS_TEXT) {
        return WsEventType::Text;
    }
    if (flags & CURLWS_BINARY) {
        return WsEventType::Binary;
    }
    if (flags & CURLWS_PING) {
        return WsEventType::Ping;
    }
    if (flags & CURLWS_PONG) {
        return WsEventType::Pong;
    }
    if (flags & CURLWS_CLOSE) {
        return WsEventType::Close;
    }
    return std::nullopt;
}

CURLcode receivePayload(CURL *curl,
                        const std::vector<std::uint8_t> &expected,
                        unsigned int expectedFlag,
                        std::chrono::steady_clock::time_point deadline,
                        std::vector<std::uint8_t> &received)
{
    bool messageComplete   = false;
    curl_off_t frameOffset = 0;

    while (!messageComplete) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return CURLE_OPERATION_TIMEDOUT;
        }

        std::uint8_t buffer[4096];
        std::size_t nread                = 0;
        const struct curl_ws_frame *meta = nullptr;
        const CURLcode result = curl_ws_recv(curl, buffer, sizeof(buffer), &nread, &meta);
        if (result == CURLE_AGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        if (result != CURLE_OK) {
            return result;
        }
        if (!meta || !(static_cast<unsigned int>(meta->flags) & expectedFlag)
            || (meta->flags & CURLWS_CLOSE)) {
            return CURLE_RECV_ERROR;
        }
        if (meta->offset != frameOffset || meta->bytesleft < 0
            || received.size() + nread > expected.size()) {
            return CURLE_RECV_ERROR;
        }

        received.insert(received.end(), buffer, buffer + nread);
        frameOffset += static_cast<curl_off_t>(nread);
        if (meta->bytesleft == 0) {
            if (meta->flags & CURLWS_CONT) {
                frameOffset = 0;
            } else {
                messageComplete = true;
            }
        }
    }

    return CURLE_OK;
}

CURLcode sendPayload(CURL *curl,
                     const std::vector<std::uint8_t> &payload,
                     unsigned int flags,
                     std::chrono::steady_clock::time_point deadline)
{
    std::size_t offset = 0;
    do {
        if (std::chrono::steady_clock::now() >= deadline) {
            return CURLE_OPERATION_TIMEDOUT;
        }
        std::size_t sent   = 0;
        const void *buffer = payload.empty() ? static_cast<const void *>("")
                                             : payload.data() + offset;
        const CURLcode result = curl_ws_send(curl, buffer, payload.size() - offset, &sent, 0, flags);
        if (sent > payload.size() - offset) {
            return CURLE_SEND_ERROR;
        }
        offset += sent;
        if (result != CURLE_OK && result != CURLE_AGAIN) {
            return result;
        }
        if (result == CURLE_OK && offset == payload.size()) {
            return CURLE_OK;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (offset < payload.size() || payload.empty());
    return CURLE_SEND_ERROR;
}

CURLcode exchangePayload(CURL *curl,
                         const std::vector<std::uint8_t> &payload,
                         bool ping,
                         std::chrono::steady_clock::time_point deadline,
                         EventRecorder &recorder)
{
    const CURLcode sent = sendPayload(curl, payload, ping ? CURLWS_PING : CURLWS_BINARY, deadline);
    if (sent != CURLE_OK) {
        return sent;
    }
    // SEND 只证明原生发送调用消费了全部载荷，对端回显必须另记 receive。
    if (!recorder.record(WsEvent{ping ? WsEventType::Ping : WsEventType::Binary, payload, "send"})) {
        return CURLE_WRITE_ERROR;
    }
    std::vector<std::uint8_t> received;
    const CURLcode result = receivePayload(curl,
                                           payload,
                                           ping ? CURLWS_PONG : CURLWS_BINARY,
                                           deadline,
                                           received);
    if (result != CURLE_OK) {
        return result;
    }
    const bool payloadMatches = received == payload;
    if (!recorder.record(
            WsEvent{ping ? WsEventType::Pong : WsEventType::Binary, std::move(received)})) {
        return CURLE_WRITE_ERROR;
    }
    return payloadMatches ? CURLE_OK : CURLE_RECV_ERROR;
}

CURLcode runSmallMessageScenario(CURL *curl,
                                 std::chrono::milliseconds timeout,
                                 EventRecorder &recorder)
{
    static constexpr char kPattern[] = "0123456789";
    const auto deadline              = std::chrono::steady_clock::now() + timeout;
    for (std::size_t length = 1; length <= 10; ++length) {
        std::vector<std::uint8_t> payload;
        payload.reserve(length);
        for (std::size_t index = 0; index < length; ++index) {
            payload.push_back(static_cast<std::uint8_t>(kPattern[index]));
        }
        for (int repeat = 0; repeat < 2; ++repeat) {
            const CURLcode result = exchangePayload(curl, payload, false, deadline, recorder);
            if (result != CURLE_OK) {
                return result;
            }
        }
    }
    return CURLE_OK;
}

CURLcode receiveServerFrames(CURL *curl, std::chrono::milliseconds timeout, EventRecorder &recorder)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::optional<BufferedMessage> buffered;
    while (std::chrono::steady_clock::now() < deadline) {
        std::uint8_t buffer[4096];
        std::size_t nread                = 0;
        const struct curl_ws_frame *meta = nullptr;
        const CURLcode result = curl_ws_recv(curl, buffer, sizeof(buffer), &nread, &meta);
        if (result == CURLE_AGAIN) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (result != CURLE_OK) {
            return result;
        }
        if (!meta) {
            return CURLE_RECV_ERROR;
        }
        const auto maybeType = eventTypeFromFlags(meta->flags);
        if (!maybeType.has_value()) {
            return CURLE_RECV_ERROR;
        }
        if (!buffered.has_value()) {
            buffered = BufferedMessage{static_cast<unsigned int>(meta->flags), {}};
        }
        if (meta->offset != static_cast<curl_off_t>(buffered->data.size())) {
            return CURLE_RECV_ERROR;
        }
        buffered->data.insert(buffered->data.end(), buffer, buffer + nread);
        if (meta->bytesleft != 0) {
            continue;
        }
        const WsEvent event{*maybeType, std::move(buffered->data)};
        buffered.reset();
        if (!recorder.record(event)) {
            return CURLE_WRITE_ERROR;
        }
        if (event.type == WsEventType::Ping) {
            const CURLcode pong = sendPayload(curl, event.payload, CURLWS_PONG, deadline);
            if (pong != CURLE_OK) {
                return pong;
            }
            if (!recorder.record(WsEvent{WsEventType::Pong, event.payload, "send"})) {
                return CURLE_WRITE_ERROR;
            }
        }
        if (event.type == WsEventType::Close) {
            return CURLE_OK;
        }
    }
    return CURLE_OPERATION_TIMEDOUT;
}

int runScenario(const std::string &scenario,
                const std::string &url,
                const std::string &outFile,
                std::chrono::milliseconds timeout)
{
    CURLcode result = curl_global_init(CURL_GLOBAL_ALL);
    if (result != CURLE_OK) {
        std::cerr << "curl_global_init failed: " << curl_easy_strerror(result) << "\n";
        return 2;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        curl_global_cleanup();
        std::cerr << "curl_easy_init failed\n";
        return 2;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(curl, CURLOPT_WS_OPTIONS, CURLWS_NOAUTOPONG);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout.count()));
    result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
        std::cerr << "curl_easy_perform failed: " << curl_easy_strerror(result) << "\n";
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 3;
    }

    EventRecorder recorder(outFile);
    if (!recorder.isOpen()) {
        curl_easy_cleanup(curl);
        curl_global_cleanup();
        return 5;
    }
    if (scenario == "ws_data_small") {
        result = runSmallMessageScenario(curl, timeout, recorder);
    } else if (scenario == "ws_pingpong_small") {
        const std::vector<std::uint8_t> payload(125, static_cast<std::uint8_t>('x'));
        result = exchangePayload(curl,
                                 payload,
                                 true,
                                 std::chrono::steady_clock::now() + timeout,
                                 recorder);
    } else {
        result = receiveServerFrames(curl, timeout, recorder);
    }
    curl_easy_cleanup(curl);
    curl_global_cleanup();
    if (result != CURLE_OK) {
        std::cerr << "WebSocket scenario failed: " << curl_easy_strerror(result) << "\n";
        return 4;
    }
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 4) {
        std::cerr << "usage: qcurl_lc_ws_baseline <scenario> <url> <out_file> [timeout_ms]\n";
        return 1;
    }

    const std::string scenario = argv[1];
    const std::string url      = argv[2];
    const std::string outFile  = argv[3];
    std::chrono::milliseconds timeout{20000};
    if (argc >= 5) {
        const auto timeoutMs = qcurl::lc::parseInt<long long>(argv[4]);
        if (!timeoutMs.has_value() || *timeoutMs < 0) {
            return 1;
        }
        timeout = std::chrono::milliseconds(*timeoutMs);
    }

    return runScenario(scenario, url, outFile, timeout);
}
