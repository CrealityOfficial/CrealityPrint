#include "slic3r/GUI/simple/bridge/SAgentMqttBridge.hpp"

#include <boost/asio.hpp>

#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using boost::asio::ip::tcp;
using Bridge = Slic3r::GUI::Bridge::SAgentMqttBridge;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<unsigned char>;

namespace {
void require(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

// Local MQTT 3.1.1 broker. Tests control exactly when the client receives PUBACK.
Bytes read_packet(tcp::socket& socket, unsigned char expected)
{
    auto read_byte = [&] {
        unsigned char value;
        boost::asio::read(socket, boost::asio::buffer(&value, 1));
        return value;
    };
    require(read_byte() == expected, "unexpected MQTT control byte");
    size_t length = 0;
    for (unsigned shift = 0; ; shift += 7) {
        require(shift < 28, "invalid MQTT remaining length");
        const auto b = read_byte();
        length |= size_t(b & 127) << shift;
        if ((b & 128) == 0)
            break;
    }
    Bytes packet(length);
    boost::asio::read(socket, boost::asio::buffer(packet));
    return packet;
}

void send_packet(tcp::socket& socket, const Bytes& packet)
{
    boost::asio::write(socket, boost::asio::buffer(packet));
}

tcp::socket accept_client(tcp::acceptor& listener, const Bridge& bridge)
{
    auto socket = listener.accept();
    read_packet(socket, 0x10); // CONNECT
    send_packet(socket, {0x20, 2, 0, 0});
    for (int i = 0; i < 2; ++i) {
        const auto sub = read_packet(socket, 0x82);
        send_packet(socket, {0x90, 3, sub.at(0), sub.at(1), 1});
    }
    const auto deadline = Clock::now() + 3s;
    while (!bridge.GetStatus().connected && Clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
    require(bridge.GetStatus().connected, "bridge did not connect");
    return socket;
}

const std::string prefix = "sagent/default/test-client/tool/";

Bytes read_publish(tcp::socket& socket, const std::string& kind, const std::string& request)
{
    const auto packet = read_packet(socket, 0x32); // PUBLISH, QoS 1, not retained
    const size_t end = 2 + (packet.at(0) << 8) + packet.at(1);
    require(packet.size() > end + 2, "truncated PUBLISH");
    require(std::string(packet.begin() + 2, packet.begin() + end) == prefix + kind, "out-of-order topic");
    const auto body = Bridge::Json::parse(packet.begin() + end + 2, packet.end());
    require(body.at("request_id") == request, "stale or out-of-order response");
    if (request == "large" || request == "timeout")
        require(body.at("result").at("a2a_global_images").at("front").get_ref<const std::string&>().size() ==
                1124000 + sizeof("data:image/png;base64,") - 1, "truncated image");
    return {0x40, 2, packet[end], packet[end + 1]}; // PUBACK
}

// A Paho callback can hold the library lock. Enqueuing an image must never
// wait for that lock, even while the callback is still running.
void check_callback_races(tcp::acceptor& listener, const Bridge::Config& config, const Bridge::Json& image)
{
    std::promise<void> arrived, release, lost;
    auto bridge = std::make_unique<Bridge>();
    require(bridge->Start(config), "callback test start failed");
    auto socket = accept_client(listener, *bridge);
    bridge->SetMessageHandler([&arrived, gate = release.get_future().share()](const Bridge::Json&) {
        arrived.set_value();
        gate.wait_for(3s);
    });
    const std::string topic = prefix + "request";
    Bytes packet{0x30, static_cast<unsigned char>(topic.size() + 4), 0, static_cast<unsigned char>(topic.size())};
    packet.insert(packet.end(), topic.begin(), topic.end());
    packet.insert(packet.end(), {'{', '}'});
    send_packet(socket, packet);
    require(arrived.get_future().wait_for(2s) == std::future_status::ready, "no MQTT request callback");
    auto queued = std::async(std::launch::async, [&] { return bridge->PublishToolResponse("result", image); });
    const bool prompt = queued.wait_for(1s) == std::future_status::ready;
    release.set_value();
    require(prompt && queued.get(), "capture enqueue blocked on Paho callback");
    send_packet(socket, read_publish(socket, "result", "callback"));

    // Pause between scheduling a reconnect and creating its thread. Destruction
    // must invalidate the pending start, even without an earlier explicit Stop.
    bridge->SetStatusHandler([&lost](const Bridge::StatusSnapshot& status) {
        if (status.reconnect_scheduled) {
            lost.set_value();
            std::this_thread::sleep_for(250ms);
        }
    });
    socket.close();
    require(lost.get_future().wait_for(3s) == std::future_status::ready, "no connection loss callback");
    bridge->SetStatusHandler({});
    bridge.reset();
}
} // namespace

int main()
try {
    boost::asio::io_context io;
    tcp::acceptor listener(io, {boost::asio::ip::address_v4::loopback(), 0});
    Bridge::Config config;
    config.host = "127.0.0.1";
    config.port = listener.local_endpoint().port();
    config.client_id = "test-client";
    config.session_id = "first";
    Bridge bridge;
    require(bridge.Start(config), "start failed");
    auto socket = accept_client(listener, bridge);

    const std::string image = "data:image/png;base64," + std::string(1124000, 'A');
    const auto capture = [&](const std::string& id) -> Bridge::Json {
        return {{"request_id", id}, {"ok", true},
                {"result", {{"tool", "capture_model_views"}, {"a2a_global_images", {{"front", image}}}}}};
    };
    auto check_sync = [&](const std::string& kind, const Bridge::Json& payload, bool web = false) {
        auto sent = std::async(std::launch::async, [&] {
            return web ? bridge.Publish(prefix + kind, payload) : bridge.PublishToolResponse(kind, payload);
        });
        const auto ack = read_publish(socket, kind, payload.at("request_id").get<std::string>());
        require(sent.wait_for(100ms) == std::future_status::timeout, "synchronous path returned before PUBACK");
        send_packet(socket, ack);
        require(sent.get(), "synchronous publish failed");
    };

    check_sync("ack", {{"request_id", "ack"}});
    check_sync("progress", {{"request_id", "progress"}});
    check_sync("result", {{"request_id", "other"}, {"result", {{"tool", "other"}, {"image", image}}}});
    check_sync("result", capture("web"), true);

    auto single = capture("single");
    single["result"].erase("a2a_global_images");
    single["result"]["views"] = Bridge::Json::array({{{"data_url", image}}});
    require(bridge.PublishToolResponse("result", single), "single-object capture rejected");
    send_packet(socket, read_publish(socket, "result", "single"));

    const auto start = Clock::now();
    require(bridge.PublishToolResponse("result", capture("large")), "capture rejected");
    require(Clock::now() - start < 1s, "caller waited for capture PUBACK");
    const auto delayed = read_publish(socket, "result", "large");
    require(bridge.PublishToolResponse("result", capture("timeout")), "second capture rejected");
    const auto late = read_publish(socket, "result", "timeout");
    check_sync("ack", {{"request_id", "next"}});

    std::this_thread::sleep_for(5300ms);
    require(bridge.GetStatus().last_error.empty(), "capture timed out after only 5 seconds");
    send_packet(socket, delayed);
    while (bridge.GetStatus().last_error.empty() && Clock::now() - start < 18s)
        std::this_thread::sleep_for(10ms);
    const auto status = bridge.GetStatus();
    require(Clock::now() - start >= 15s && status.last_error_code == "mqtt_timeout" &&
            status.last_error.find("15000ms") != std::string::npos, "missing capture timeout");
    send_packet(socket, late);

    require(bridge.PublishToolResponse("result", capture("stop")), "capture before shutdown rejected");
    read_publish(socket, "result", "stop");
    const auto stop = Clock::now();
    bridge.Stop();
    require(Clock::now() - stop < 2s, "shutdown waited for image timeout");

    require(bridge.Start(config), "restart failed");
    socket = accept_client(listener, bridge);
    const auto no_image = Clock::now();
    require(!bridge.PublishToolResponse("result", {{"request_id", "empty"},
            {"result", {{"tool", "capture_model_views"}, {"a2a_object_images", Bridge::Json::object()}}}}),
            "empty capture did not wait for delivery");
    require(Clock::now() - no_image >= 5s && bridge.GetStatus().last_error.find("5000ms") != std::string::npos,
            "non-image timeout changed");
    send_packet(socket, read_publish(socket, "result", "empty"));
    bridge.Stop();
    check_callback_races(listener, config, capture("callback"));
    std::cout << "SAgent MQTT publish checks passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
