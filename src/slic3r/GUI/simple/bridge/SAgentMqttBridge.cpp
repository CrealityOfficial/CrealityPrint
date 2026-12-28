#include "SAgentMqttBridge.hpp"
#include "slic3r/GUI/print_manage/App/mqtt_client.h"

#include <boost/algorithm/string.hpp>
#include <boost/log/trivial.hpp>
#include <boost/beast/core/detail/base64.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace Slic3r {
namespace GUI {
namespace Bridge {

namespace {

std::string trim_copy(const std::string& value)
{
    return boost::algorithm::trim_copy(value);
}

std::string build_broker_url(const std::string& host, int port)
{
    if (host.rfind("tcp://", 0) == 0 || host.rfind("ssl://", 0) == 0)
        return host;
    return "tcp://" + host + ":" + std::to_string(port > 0 ? port : 1883);
}

std::string build_tool_topic(const SAgentMqttBridge::Config& config, const std::string& kind)
{
    return config.topic_prefix + "/" + config.tenant_id + "/" + config.client_id + "/tool/" + kind;
}

std::string build_workflow_update_topic(const SAgentMqttBridge::Config& config)
{
    return config.topic_prefix + "/" + config.tenant_id + "/" + config.client_id + "/workflow/update";
}


// This compares the principal of an already authenticated connection only.
// Authentication itself remains the broker's responsibility.
nlohmann::json signed_mqtt_claims(const std::string& password)
{
    if (password.size() > 16384 || password.rfind("v1.", 0) != 0)
        return nullptr;
    const auto end = password.find('.', 3);
    if (end == std::string::npos || end + 1 == password.size() ||
        password.find('.', end + 1) != std::string::npos)
        return nullptr;
    std::string encoded = password.substr(3, end - 3);
    if (encoded.empty() || encoded.size() % 4 == 1 ||
        encoded.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos)
        return nullptr;
    std::replace(encoded.begin(), encoded.end(), '-', '+');
    std::replace(encoded.begin(), encoded.end(), '_', '/');
    encoded.append((4 - encoded.size() % 4) % 4, '=');
    std::string decoded(boost::beast::detail::base64::decoded_size(encoded.size()), '\0');
    const auto size = boost::beast::detail::base64::decode(decoded.data(), encoded.data(), encoded.size());
    decoded.resize(size.first);
    auto claims = nlohmann::json::parse(decoded, nullptr, false);
    if (!claims.is_object())
        return nullptr;
    for (const auto* key : {"tenant_id", "client_id", "user_id", "topic_prefix"}) {
        if (!claims.contains(key) || !claims[key].is_string() || claims[key].get<std::string>().empty())
            return nullptr;
    }
    if (!claims.contains("expires_at") || !claims["expires_at"].is_number_integer())
        return nullptr;
    return claims;
}

bool same_mqtt_connection(const SAgentMqttBridge::Config& previous,
                          const SAgentMqttBridge::Config& next)
{
    if (previous.api_base != next.api_base ||
        build_broker_url(previous.host, previous.port) != build_broker_url(next.host, next.port) ||
        previous.client_id != next.client_id || previous.tenant_id != next.tenant_id ||
        previous.topic_prefix != next.topic_prefix || previous.username != next.username)
        return false;
    // Legacy/static credentials have no principal claims and must match exactly.
    if (next.password.rfind("v1.", 0) != 0)
        return previous.password == next.password;
    const auto old_claims = signed_mqtt_claims(previous.password);
    const auto new_claims = signed_mqtt_claims(next.password);
    if (old_claims.is_null() || new_claims.is_null() ||
        new_claims["expires_at"] <= static_cast<std::int64_t>(std::time(nullptr)))
        return false;
    for (const auto* key : {"tenant_id", "client_id", "user_id", "topic_prefix"}) {
        if (old_claims[key] != new_claims[key])
            return false;
    }
    return new_claims["tenant_id"] == next.tenant_id &&
        new_claims["client_id"] == next.client_id && new_claims["topic_prefix"] == next.topic_prefix &&
        next.username == next.tenant_id + ":" + next.client_id;
}

std::string build_bridge_error_message(const std::string& prefix, const std::string& detail)
{
    const std::string normalized_detail = trim_copy(detail);
    if (normalized_detail.empty())
        return prefix;
    return prefix + ": " + normalized_detail;
}

std::string normalize_disconnect_cause(const std::string& cause)
{
    const std::string normalized = trim_copy(cause);
    return normalized.empty() ? "unknown" : normalized;
}

std::string format_reported_error(
    const std::string& code,
    const std::string& message,
    const std::string& disconnect_cause = std::string())
{
    std::ostringstream stream;
    if (!trim_copy(code).empty())
        stream << "[" << trim_copy(code) << "] ";
    stream << trim_copy(message);
    if (!trim_copy(disconnect_cause).empty())
        stream << " (cause=" << trim_copy(disconnect_cause) << ")";
    return trim_copy(stream.str());
}

constexpr size_t max_pending_captures = 20; // MQTTClient's in-flight limit
constexpr auto capture_timeout = std::chrono::milliseconds(15000);

bool contains_image(const nlohmann::json& value)
{
    if (value.is_string())
        return value.get_ref<const std::string&>().rfind("data:image/", 0) == 0;
    return value.is_structured() && std::any_of(value.begin(), value.end(), contains_image);
}

} // namespace

struct SAgentMqttBridge::Capture {
    Json payload;
    int qos;
    std::string topic, request_id, session;
    std::weak_ptr<MQTTClient> client;
    mqtt::delivery_token_ptr token{};
    std::chrono::steady_clock::time_point deadline{};
};

SAgentMqttBridge::SAgentMqttBridge() = default;

SAgentMqttBridge::~SAgentMqttBridge()
{
    Stop();
}

void SAgentMqttBridge::SetMessageHandler(MessageHandler handler)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_message_handler = std::move(handler);
}

void SAgentMqttBridge::SetStatusHandler(StatusHandler handler)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_status_handler = std::move(handler);
}

bool SAgentMqttBridge::Start(const Config& config)
{
    Config normalized = config;
    normalized.host = trim_copy(normalized.host);
    normalized.topic_prefix = NormalizeTopicPart(normalized.topic_prefix, "sagent");
    normalized.tenant_id = NormalizeTopicPart(normalized.tenant_id, "default");
    normalized.client_id = trim_copy(normalized.client_id);
    normalized.session_id = trim_copy(normalized.session_id);
    normalized.api_base = trim_copy(normalized.api_base);
    while (!normalized.api_base.empty() && normalized.api_base.back() == '/')
        normalized.api_base.pop_back();

    if (normalized.host.empty()) {
        Stop();
        SetError("Missing SAgent MQTT host.", "mqtt_invalid_config");
        return false;
    }
    if (normalized.client_id.empty()) {
        Stop();
        SetError("Missing SAgent MQTT client_id.", "mqtt_invalid_config");
        return false;
    }

    // Paho can hold its own lock while calling HandleConnectionLost, which takes m_mutex.
    std::shared_ptr<MQTTClient> current;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        current = m_client;
    }
    bool reused = false;
    if (current && current->isConnected()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stop_reconnect && m_client == current && m_status.connected &&
            same_mqtt_connection(m_config, normalized)) {
            // Topics are scoped to tenant/client, not chat sessions. Keep the
            // subscribed socket and bind the new chat. Fresh credentials are
            // retained for reconnecting after a future network interruption.
            m_config = normalized;
            m_status.session_id = normalized.session_id;
            reused = true;
        }
    }
    current.reset();
    if (reused) {
        BOOST_LOG_TRIVIAL(info) << "[SAgentMQTT][SessionBound] reused_connection=true session_id="
                               << normalized.session_id << " client_id=" << normalized.client_id;
        EmitStatus();
        return true;
    }

    Stop();

    const std::string broker_url = build_broker_url(normalized.host, normalized.port);

    BOOST_LOG_TRIVIAL(warning)
        << "[SAgentMQTT][BridgeStart] broker_url=" << broker_url
        << " tenant_id=" << normalized.tenant_id
        << " client_id=" << normalized.client_id
        << " topic_prefix=" << normalized.topic_prefix
        << " session_id=" << normalized.session_id
        << " username=" << normalized.username;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = normalized;
        m_stop_reconnect = false;
        m_status.connected = false;
        m_status.connecting = true;
        m_status.broker_url = broker_url;
        m_status.topic_prefix = normalized.topic_prefix;
        m_status.tenant_id = normalized.tenant_id;
        m_status.client_id = normalized.client_id;
        m_status.session_id = normalized.session_id;
        m_status.request_topic = build_tool_topic(normalized, "request");
        m_status.workflow_update_topic = build_workflow_update_topic(normalized);
        m_status.last_error.clear();
        m_status.last_error_code.clear();
        m_status.last_disconnect_cause.clear();
        m_status.reconnect_attempt = 0;
        m_status.reconnect_scheduled = false;
    }
    EmitStatus();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop_reconnect)
            return false;
        m_connect_running = true;
        const auto generation = ++m_connect_generation;
        m_connect_thread = std::thread([this, generation] {
            InitialConnect(generation);
            PublishCaptures();
        });
    }
    return true;
}

void SAgentMqttBridge::Stop()
{
    StopConnectThread();
    StopReconnectLoop();

    std::shared_ptr<MQTTClient> client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop_reconnect = true;
        m_captures.clear();
        client = std::move(m_client);
        m_config = Config();
        m_status.connected = false;
        m_status.connecting = false;
        m_status.last_error.clear();
        m_status.last_error_code.clear();
        m_status.last_disconnect_cause.clear();
        m_status.reconnect_attempt = 0;
        m_status.reconnect_scheduled = false;
    }

    if (client) {
        try {
            if (client->isConnected())
                client->disconnect();
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "[SAgentMqttBridge] disconnect failed: " << e.what();
        }
    }
    // Keep late callbacks stopped until the next Start initializes a new connection.
    EmitStatus();
}

bool SAgentMqttBridge::PublishToolResponse(const std::string& kind, const Json& payload, int qos)
{
    if (!IsAllowedToolResponseKind(kind)) {
        SetError("Rejected SAgent MQTT tool response kind: " + kind);
        return false;
    }
    const auto result = payload.find("result");
    if (kind == "result" && result != payload.end() && result->contains("tool") &&
        result->at("tool") == "capture_model_views" && contains_image(*result)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop_reconnect || !m_client || !m_status.connected || m_captures.size() >= max_pending_captures)
            return false;
        m_captures.push_back({payload, qos, BuildToolTopic(kind), payload.value("request_id", ""),
                              m_config.session_id, m_client});
        m_reconnect_cv.notify_all();
        return true;
    }
    return Publish(BuildToolTopic(kind), payload, qos);
}

void SAgentMqttBridge::PublishCaptures()
{
    using namespace std::chrono;
    std::list<Capture> pending;
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            auto can_send = [&] { return !m_captures.empty() && pending.size() < max_pending_captures; };
            auto ready = [&] { return m_stop_reconnect || can_send(); };
            if (pending.empty())
                m_reconnect_cv.wait(lock, ready);
            else
                m_reconnect_cv.wait_for(lock, milliseconds(50), ready);
            if (m_stop_reconnect)
                return;
            while (can_send())
                pending.splice(pending.end(), m_captures, m_captures.begin());
        }

        // Each capture has its own PUBACK deadline. Never hold the bridge lock during I/O.
        pending.remove_if([this](Capture& capture) {
            auto client = capture.client.lock();
            try {
                auto body = capture.token ? std::string() : capture.payload.dump();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_stop_reconnect || !client || !m_status.connected ||
                        m_client != client || m_config.session_id != capture.session)
                        return true;
                }
                if (!capture.token) {
                    capture.payload = nullptr;
                    BOOST_LOG_TRIVIAL(info) << "[SAgentMQTT][BridgePublish] topic=" << capture.topic
                        << " qos=" << capture.qos << " request_id=" << capture.request_id << " bytes=" << body.size();
                    capture.token = client->publishAsync(capture.topic, std::move(body), capture.qos);
                    capture.deadline = steady_clock::now() + capture_timeout;
                }
                if (!capture.token)
                    throw std::runtime_error("Missing MQTT publish token");
                if (!capture.token->try_wait()) {
                    if (steady_clock::now() < capture.deadline)
                        return false;
                    throw std::runtime_error("MQTT publish timed out after " + std::to_string(capture_timeout.count()) + "ms");
                }
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(warning) << "[SAgentMQTT] capture_model_views publish failed request_id="
                                           << capture.request_id << " error=" << e.what();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_stop_reconnect || m_client != client || m_config.session_id != capture.session || !m_status.connected)
                        return true;
                    m_status.last_error_code = ClassifyErrorCode(e.what());
                    m_status.last_error = format_reported_error(m_status.last_error_code, e.what());
                }
                EmitStatus();
            }
            return true;
        });
    }
}

bool SAgentMqttBridge::Publish(const std::string& topic, const Json& payload, int qos)
{
    std::shared_ptr<MQTTClient> client;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        client = m_client;
    }

    if (!client || !client->isConnected()) {
        SetError("SAgent MQTT bridge is not connected.", "mqtt_not_connected");
        return false;
    }
    if (!IsAllowedPublishTopic(topic)) {
        SetError("Rejected SAgent MQTT publish topic: " + topic, "mqtt_publish_topic_rejected");
        return false;
    }

    try {
        const auto body = payload.dump();
        BOOST_LOG_TRIVIAL(warning)
            << "[SAgentMQTT][BridgePublish] topic=" << topic
            << " qos=" << qos
            << (body.find(";base64,") == std::string::npos ? " payload=" + body : " bytes=" + std::to_string(body.size()));
        if (client->publish(topic, body, qos, false))
            return true;
        SetError(
            build_bridge_error_message("Failed to publish SAgent MQTT message", client->getLastError()),
            ClassifyErrorCode(client->getLastError()));
        return false;
    } catch (const std::exception& e) {
        SetError(e.what(), ClassifyErrorCode(e.what()));
        return false;
    }
}

SAgentMqttBridge::StatusSnapshot SAgentMqttBridge::GetStatus() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

std::string SAgentMqttBridge::ClassifyErrorCode(const std::string& message)
{
    const std::string normalized = boost::algorithm::to_lower_copy(trim_copy(message));
    if (normalized.empty())
        return "mqtt_error";
    if (normalized.find("not authorized") != std::string::npos ||
        normalized.find("bad user name or password") != std::string::npos ||
        normalized.find("identifier rejected") != std::string::npos ||
        normalized.find("auth") != std::string::npos ||
        normalized.find("password") != std::string::npos ||
        normalized.find("signed_password_expire") != std::string::npos ||
        normalized.find("signed_password_expired") != std::string::npos ||
        normalized.find("forbidden") != std::string::npos) {
        return "mqtt_auth_failed";
    }
    if (normalized.find("timed out") != std::string::npos ||
        normalized.find("timeout") != std::string::npos) {
        return "mqtt_timeout";
    }
    if (normalized.find("server unavailable") != std::string::npos ||
        normalized.find("service unavailable") != std::string::npos ||
        normalized.find("connection refused") != std::string::npos ||
        normalized.find("refused") != std::string::npos) {
        return "mqtt_server_unavailable";
    }
    if (normalized.find("subscribe") != std::string::npos) {
        return "mqtt_subscribe_failed";
    }
    if (normalized.find("publish") != std::string::npos) {
        return "mqtt_publish_failed";
    }
    if (normalized.find("connection lost") != std::string::npos ||
        normalized.find("broken pipe") != std::string::npos ||
        normalized.find("network") != std::string::npos ||
        normalized.find("reset by peer") != std::string::npos) {
        return "mqtt_connection_lost";
    }
    return "mqtt_error";
}

void SAgentMqttBridge::InitialConnect(unsigned long long generation)
{
    std::unique_ptr<MQTTClient> next_client;
    std::string error_message;
    std::string error_code;
    if (ConnectClient(&next_client, &error_message, &error_code)) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop_reconnect || generation != m_connect_generation) {
                m_connect_running = false;
                return;
            }
            m_client = std::move(next_client);
            m_connect_running = false;
        }
        SetConnected(true);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop_reconnect || generation != m_connect_generation) {
            m_connect_running = false;
            return;
        }
        m_connect_running = false;
    }

    StartReconnectLoop(
        error_message.empty() ? "Failed to connect to SAgent MQTT broker." : error_message,
        error_code,
        std::string());
}

void SAgentMqttBridge::StopConnectThread()
{
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop_reconnect = true;
        ++m_connect_generation;
        if (m_connect_thread.joinable())
            thread_to_join = std::move(m_connect_thread);
        m_connect_running = false;
    }

    m_reconnect_cv.notify_all();
    if (thread_to_join.joinable())
        thread_to_join.join();
}
bool SAgentMqttBridge::ConnectClient(
    std::unique_ptr<MQTTClient>* out_client,
    std::string* error_message,
    std::string* error_code)
{
    if (out_client == nullptr)
        return false;

    Config config;
    std::string broker_url;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        config = m_config;
        broker_url = m_status.broker_url;
    }

    try {
        std::unique_ptr<MQTTClient> next_client(new MQTTClient(broker_url, config.client_id));
        next_client->setConnectionLostCallback([this](const std::string& cause) {
            HandleConnectionLost(cause);
        });

        if (!next_client->connect(config.username, config.password)) {
            const std::string detail = next_client->getLastError();
            const std::string message = build_bridge_error_message(
                "Failed to connect to SAgent MQTT broker",
                detail);
            if (error_message)
                *error_message = message;
            if (error_code)
                *error_code = ClassifyErrorCode(detail.empty() ? message : detail);
            return false;
        }

        if (!SubscribeClient(next_client.get(), error_message, error_code))
            return false;

        *out_client = std::move(next_client);
        return true;
    } catch (const std::exception& e) {
        if (error_message)
            *error_message = build_bridge_error_message("Failed to initialize SAgent MQTT client", e.what());
        if (error_code)
            *error_code = ClassifyErrorCode(e.what());
        return false;
    }
}

bool SAgentMqttBridge::SubscribeClient(
    MQTTClient* client,
    std::string* error_message,
    std::string* error_code)
{
    if (client == nullptr) {
        if (error_message)
            *error_message = "SAgent MQTT client is not initialized.";
        if (error_code)
            *error_code = "mqtt_client_missing";
        return false;
    }

    const StatusSnapshot status = GetStatus();
    const std::string request_topic = status.request_topic;
    const std::string workflow_update_topic = status.workflow_update_topic;
    BOOST_LOG_TRIVIAL(warning)
        << "[SAgentMQTT][Subscribe] request_topic=" << request_topic
        << " workflow_update_topic=" << workflow_update_topic;

    if (!client->subscribe(request_topic, 1, [this](const std::string& topic, const std::string& payload) {
            HandleIncomingMessage(topic, payload);
        })) {
        const std::string detail = client->getLastError();
        const std::string message = build_bridge_error_message(
            "Failed to subscribe SAgent MQTT request topic",
            detail);
        if (error_message)
            *error_message = message;
        if (error_code)
            *error_code = ClassifyErrorCode(detail.empty() ? message : detail);
        return false;
    }

    if (!workflow_update_topic.empty() &&
        !client->subscribe(workflow_update_topic, 1, [this](const std::string& topic, const std::string& payload) {
            HandleIncomingMessage(topic, payload);
        })) {
        const std::string detail = client->getLastError();
        const std::string message = build_bridge_error_message(
            "Failed to subscribe SAgent MQTT workflow update topic",
            detail);
        if (error_message)
            *error_message = message;
        if (error_code)
            *error_code = ClassifyErrorCode(detail.empty() ? message : detail);
        return false;
    }

    return true;
}

void SAgentMqttBridge::HandleConnectionLost(const std::string& cause)
{
    const std::string normalized_cause = normalize_disconnect_cause(cause);
    StartReconnectLoop(
        build_bridge_error_message("SAgent MQTT connection lost", normalized_cause),
        ClassifyErrorCode(cause.empty() ? "connection lost" : cause),
        normalized_cause);
}

void SAgentMqttBridge::StartReconnectLoop(
    const std::string& message,
    const std::string& code,
    const std::string& disconnect_cause)
{
    std::thread thread_to_join;
    bool should_start = false;
    unsigned long long generation = 0;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop_reconnect)
            return;
        const std::string normalized_code = code.empty() ? ClassifyErrorCode(message) : code;
        m_status.connected = false;
        m_status.connecting = true;
        m_status.last_error = format_reported_error(normalized_code, message, disconnect_cause);
        m_status.last_error_code = normalized_code;
        if (!disconnect_cause.empty())
            m_status.last_disconnect_cause = disconnect_cause;
        m_status.reconnect_scheduled = true;
        if (!m_reconnect_running) {
            if (m_reconnect_thread.joinable())
                thread_to_join = std::move(m_reconnect_thread);
            m_reconnect_running = true;
            generation = ++m_reconnect_generation;
            should_start = true;
        }
    }

    EmitStatus();

    if (thread_to_join.joinable())
        thread_to_join.join();

    if (should_start) {
        // Stop can invalidate this reconnect while the status handler runs or the old thread joins.
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_stop_reconnect && generation == m_reconnect_generation)
            m_reconnect_thread = std::thread(&SAgentMqttBridge::ReconnectLoop, this, generation);
    }
}

void SAgentMqttBridge::ReconnectLoop(unsigned long long generation)
{
    int attempt = 0;

    while (true) {
        std::shared_ptr<MQTTClient> retired;
        const auto wait_delay = std::chrono::milliseconds(std::min(30000, 2000 * (attempt + 1)));
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (m_stop_reconnect || generation != m_reconnect_generation)
                break;
            m_status.connected = false;
            m_status.connecting = true;
            m_status.reconnect_scheduled = true;
            m_status.reconnect_attempt = attempt + 1;
            if (m_reconnect_cv.wait_for(lock, wait_delay, [this, generation]() {
                    return m_stop_reconnect || generation != m_reconnect_generation;
                })) {
                break;
            }
            retired = std::move(m_client);
        }
        // The MQTTClient destructor also enters Paho.
        retired.reset();

        std::unique_ptr<MQTTClient> next_client;
        std::string error_message;
        std::string error_code;
        if (ConnectClient(&next_client, &error_message, &error_code)) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stop_reconnect || generation != m_reconnect_generation)
                    break;
                m_client = std::move(next_client);
                m_reconnect_running = false;
                m_status.reconnect_attempt = 0;
                m_status.reconnect_scheduled = false;
            }
            BOOST_LOG_TRIVIAL(warning)
                << "[SAgentMQTT][Reconnect] recovered generation=" << generation;
            SetConnected(true);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop_reconnect || generation != m_reconnect_generation)
                break;
            const std::string normalized_message = error_message.empty()
                ? "Failed to reconnect SAgent MQTT bridge."
                : error_message;
            const std::string normalized_code = error_code.empty()
                ? ClassifyErrorCode(normalized_message)
                : error_code;
            m_status.connected = false;
            m_status.connecting = true;
            m_status.last_error = format_reported_error(
                normalized_code,
                normalized_message,
                m_status.last_disconnect_cause);
            m_status.last_error_code = normalized_code;
            m_status.reconnect_scheduled = true;
            m_status.reconnect_attempt = attempt + 1;
        }
        BOOST_LOG_TRIVIAL(warning)
            << "[SAgentMQTT][Reconnect] attempt=" << (attempt + 1)
            << " error=" << (error_message.empty() ? "unknown" : error_message);
        EmitStatus();
        ++attempt;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (generation == m_reconnect_generation) {
            m_reconnect_running = false;
            m_status.reconnect_scheduled = false;
            if (m_stop_reconnect) {
                m_status.connecting = false;
                m_status.reconnect_attempt = 0;
            }
        }
    }
}

void SAgentMqttBridge::StopReconnectLoop()
{
    std::thread thread_to_join;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop_reconnect = true;
        ++m_reconnect_generation;
        if (m_reconnect_thread.joinable())
            thread_to_join = std::move(m_reconnect_thread);
        m_reconnect_running = false;
    }

    m_reconnect_cv.notify_all();
    if (thread_to_join.joinable())
        thread_to_join.join();
}

std::string SAgentMqttBridge::NormalizeTopicPart(const std::string& value, const std::string& fallback)
{
    std::string normalized = trim_copy(value);
    while (!normalized.empty() && normalized.front() == '/')
        normalized.erase(normalized.begin());
    while (!normalized.empty() && normalized.back() == '/')
        normalized.pop_back();
    return normalized.empty() ? fallback : normalized;
}

bool SAgentMqttBridge::IsAllowedToolResponseKind(const std::string& kind)
{
    return kind == "ack" || kind == "progress" || kind == "result";
}

std::string SAgentMqttBridge::BuildToolTopic(const std::string& kind) const
{
    return m_status.topic_prefix + "/" + m_status.tenant_id + "/" + m_status.client_id + "/tool/" + kind;
}

std::string SAgentMqttBridge::BuildWorkflowUpdateTopic() const
{
    return m_status.topic_prefix + "/" + m_status.tenant_id + "/" + m_status.client_id + "/workflow/update";
}

bool SAgentMqttBridge::IsAllowedPublishTopic(const std::string& topic) const
{
    StatusSnapshot status = GetStatus();
    const std::string prefix = status.topic_prefix + "/" + status.tenant_id + "/" + status.client_id + "/tool/";
    if (topic.rfind(prefix, 0) != 0)
        return false;
    const std::string kind = topic.substr(prefix.size());
    return IsAllowedToolResponseKind(kind);
}

void SAgentMqttBridge::HandleIncomingMessage(const std::string& topic, const std::string& payload)
{
    StatusSnapshot status = GetStatus();
    std::string message_kind;
    if (topic == status.request_topic)
        message_kind = "tool_request";
    else if (topic == status.workflow_update_topic)
        message_kind = "workflow_update";
    else {
        BOOST_LOG_TRIVIAL(warning)
            << "[SAgentMqttBridge] ignored unexpected topic=" << topic
            << " request_topic=" << status.request_topic
            << " workflow_update_topic=" << status.workflow_update_topic;
        return;
    }

    Json data = Json::parse(payload, nullptr, false);
    if (data.is_discarded() || !data.is_object()) {
        SetError("Received invalid SAgent MQTT tool request JSON.", "mqtt_invalid_payload");
        return;
    }

    if (message_kind == "workflow_update") {
        BOOST_LOG_TRIVIAL(warning)
            << "[SAgentMQTT][WorkflowUpdate] workflow_id=" << data.value("workflow_id", std::string())
            << " stage=" << data.value("stage", std::string())
            << " current_card_type="
            << (data.contains("current_card") && data["current_card"].is_object()
                    ? data["current_card"].value("card_type", std::string())
                    : std::string())
            << " current_card_task_id="
            << (data.contains("current_card") && data["current_card"].is_object()
                    ? data["current_card"].value("task_id", std::string())
                    : std::string())
            << " pending_tool="
            << (data.contains("pending_tool") && data["pending_tool"].is_object()
                    ? data["pending_tool"].value("tool", std::string())
                    : std::string())
            << " pending_request_id="
            << (data.contains("pending_tool") && data["pending_tool"].is_object()
                    ? data["pending_tool"].value("request_id", std::string())
                    : std::string())
            << " session_id=" << data.value("session_id", std::string());
    }
    data["tenant_id"] = data.value("tenant_id", status.tenant_id);
    data["client_id"] = data.value("client_id", status.client_id);
    data["message_kind"] = message_kind;
    if (!status.session_id.empty())
        data["session_id"] = data.value("session_id", status.session_id);

    MessageHandler handler;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        handler = m_message_handler;
    }
    if (handler)
        handler(data);
}

void SAgentMqttBridge::SetConnected(bool connected)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.connected = connected;
        m_status.connecting = false;
        if (connected) {
            m_status.last_error.clear();
            m_status.last_error_code.clear();
            m_status.last_disconnect_cause.clear();
            m_status.reconnect_attempt = 0;
            m_status.reconnect_scheduled = false;
        }
    }
    BOOST_LOG_TRIVIAL(warning)
        << "[SAgentMQTT][Connected] connected=" << (connected ? "true" : "false");
    EmitStatus();
}

void SAgentMqttBridge::SetError(
    const std::string& message,
    const std::string& code,
    const std::string& disconnect_cause)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.connected = false;
        m_status.connecting = false;
        const std::string normalized_code = code.empty() ? ClassifyErrorCode(message) : code;
        m_status.last_error = format_reported_error(normalized_code, message, disconnect_cause);
        m_status.last_error_code = normalized_code;
        if (!disconnect_cause.empty())
            m_status.last_disconnect_cause = disconnect_cause;
        m_status.reconnect_scheduled = false;
    }
    BOOST_LOG_TRIVIAL(warning) << "[SAgentMqttBridge] " << message;
    EmitStatus();
}

void SAgentMqttBridge::EmitStatus()
{
    StatusHandler handler;
    StatusSnapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        handler = m_status_handler;
        snapshot = m_status;
    }
    if (handler)
        handler(snapshot);
}

} // namespace Bridge
} // namespace GUI
} // namespace Slic3r
