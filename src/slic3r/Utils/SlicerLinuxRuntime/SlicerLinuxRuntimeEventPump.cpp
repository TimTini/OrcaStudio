#include "SlicerLinuxRuntimeEventPump.hpp"
#include "SlicerLinuxRuntimeRpcClient.hpp"
#include "SlicerLinuxRuntimeForwarderState.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace Slic3r::SlicerLinuxRuntime {
namespace {
std::mutex g_pump_mutex;
std::thread g_pump_thread;
std::atomic<bool> g_stop{false};

bool has_events(const nlohmann::json& j)
{
    return j.value("ok", false) && j.contains("events") && j["events"].is_array() && !j["events"].empty();
}
}

EventPump& EventPump::instance()
{
    static EventPump pump;
    return pump;
}

EventPump::~EventPump()
{
    stop();
}

void EventPump::ensure_started()
{
    std::lock_guard<std::mutex> lock(g_pump_mutex);
    if (m_running)
        return;
    g_stop = false;
    m_running = true;
    g_pump_thread = std::thread([this] { run(); });
}

void EventPump::request_stop()
{
    g_stop.store(true, std::memory_order_release);
}

void EventPump::stop()
{
    std::lock_guard<std::mutex> lock(g_pump_mutex);
    if (!m_running)
        return;
    g_stop = true;
    if (g_pump_thread.joinable())
        g_pump_thread.join();
    m_running = false;
}

void EventPump::run()
{
    using namespace std::chrono_literals;
    // Only the pump can restart a failed host. Never replay a pending request.
    unsigned attempts = 0;
    auto due = std::chrono::steady_clock::time_point{};
    while (!g_stop.load()) {
        auto& rpc = RpcClient::instance();
        if (rpc.session() < 0) {
            if (attempts < 2) {
                const auto now = std::chrono::steady_clock::now();
                if (due == std::chrono::steady_clock::time_point{})
                    due = now + (attempts == 0 ? 5s : 30s);
                if (now >= due) {
                    ++attempts;
                    due = {};
                    rpc.recover_agent();
                }
            }
            std::this_thread::sleep_for(250ms);
            continue;
        }
        if (!rpc.is_started()) {
            std::this_thread::sleep_for(250ms);
            continue;
        }

        const auto j = rpc.invoke_json("runtime.poll_events", {{"limit", 64}});
        if (!has_events(j)) {
            std::this_thread::sleep_for(80ms);
            continue;
        }

        for (const auto& ev : j["events"]) {
            const auto payload = ev.contains("payload") ? ev["payload"] : nlohmann::json::object();
            if (ev.contains("agent"))
                dispatch_agent_event(ev.value("agent", 0LL), ev.value("name", std::string()), payload);
            else if (ev.contains("tunnel"))
                dispatch_tunnel_event(ev.value("tunnel", 0LL), ev.value("name", std::string()), payload);
        }
    }
}

}
