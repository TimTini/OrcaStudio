#include "slic3r/Utils/LanIdleRetry.hpp"
#include "libslic3r/Utils.hpp"
#include "BBLPrinterAgent.hpp"
#include "BBLNetworkPlugin.hpp"
#include "NetworkAgentFactory.hpp"

#include <boost/log/trivial.hpp>

#include <chrono>
#include <thread>

namespace Slic3r {

BBLPrinterAgent::BBLPrinterAgent() = default;

// Zero denotes a plugin without WSL session tracking. Negative means disconnected.
int BBLPrinterAgent::runtime_session()
{
#ifdef _WIN32
    auto guard = BBLNetworkPlugin::lock_module_for_call();
    auto module = BBLNetworkPlugin::instance().get_networking_module();
    if (module) {
        auto session = reinterpret_cast<int (*)()>(GetProcAddress(module, "orca_runtime_session"));
        if (session) return session();
    }
#endif
    return 0;
}

BBLPrinterAgent::~BBLPrinterAgent()
{
    m_retry_shutdown.store(true, std::memory_order_release);
    std::vector<RetryWorker> retry_workers;
    {
        std::lock_guard<std::mutex> lock(m_retry_threads_mutex);
        retry_workers.swap(m_retry_workers);
    }
    for (RetryWorker& worker : retry_workers) {
        if (worker.thread.joinable())
            worker.thread.join();
    }
}

int BBLPrinterAgent::invoke_print_request_untracked(LastPrintRequestType type,
                                                    PrintParams params,
                                                    OnUpdateStatusFn update_fn,
                                                    WasCancelledFn cancel_fn,
                                                    OnWaitFn wait_fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    if (!agent) {
        return -1;
    }

    switch (type) {
    case LastPrintRequestType::start_print: {
        auto func = plugin.get_start_print();
        if (!func) {
            return -1;
        }
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_start_print_legacy>(func);
            auto legacy_params = BBLNetworkPlugin::as_legacy(params);
            return legacy_func(agent, legacy_params, update_fn, cancel_fn, wait_fn);
        }
        return func(agent, params, update_fn, cancel_fn, wait_fn);
    }
    case LastPrintRequestType::start_local_print_with_record: {
        auto func = plugin.get_start_local_print_with_record();
        if (!func) {
            return -1;
        }
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_start_local_print_with_record_legacy>(func);
            auto legacy_params = BBLNetworkPlugin::as_legacy(params);
            return legacy_func(agent, legacy_params, update_fn, cancel_fn, wait_fn);
        }
        return func(agent, params, update_fn, cancel_fn, wait_fn);
    }
    case LastPrintRequestType::start_local_print: {
        auto func = plugin.get_start_local_print();
        if (!func) {
            return -1;
        }
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_start_local_print_legacy>(func);
            auto legacy_params = BBLNetworkPlugin::as_legacy(params);
            return legacy_func(agent, legacy_params, update_fn, cancel_fn);
        }
        return func(agent, params, update_fn, cancel_fn);
    }
    case LastPrintRequestType::start_sdcard_print: {
        auto func = plugin.get_start_sdcard_print();
        if (!func) {
            return -1;
        }
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_start_sdcard_print_legacy>(func);
            auto legacy_params = BBLNetworkPlugin::as_legacy(params);
            return legacy_func(agent, legacy_params, update_fn, cancel_fn);
        }
        return func(agent, params, update_fn, cancel_fn);
    }
    default:
        return -1;
    }
}

void BBLPrinterAgent::remember_last_print_request(LastPrintRequestType type,
                                                 const PrintParams& params,
                                                 OnUpdateStatusFn,
                                                 WasCancelledFn,
                                                 OnWaitFn)
{
    std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
    m_last_print_request.session = runtime_session();
    m_last_print_request.type = type;
    m_last_print_request.params = params;
    m_last_print_request.update_fn = nullptr;
    m_last_print_request.cancel_fn = nullptr;
    m_last_print_request.wait_fn = nullptr;
    m_last_print_request.lan_retries = m_last_print_request.bmcu_retries = 0;
    m_last_print_request.lan_hash.clear();
    m_last_print_request.retry_in_flight = false;
    ++m_last_print_request.generation;
}

std::uint64_t BBLPrinterAgent::lan_retry_generation(const std::string& dev_id) const
{
    std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
    const auto& last = m_last_print_request;
    return last.params.dev_id == dev_id && last.lan_retries ? last.generation : 0;
}

bool BBLPrinterAgent::retry_last_print_request(const std::string& dev_id, std::uint64_t idle_ticket, std::uint64_t expected_generation)
{
    if (!idle_ticket) lan_idle_retry().stop();
    const int session = runtime_session();
    if (session < 0) return false;
    LastPrintRequestType type = LastPrintRequestType::none;
    PrintParams params{};
    OnUpdateStatusFn update_fn = nullptr;
    WasCancelledFn cancel_fn = nullptr;
    OnWaitFn wait_fn = nullptr;
    unsigned retry_count = 0;
    std::string previous_hash;
    long fallback = 0;
    std::uint64_t generation = 0;
    const unsigned max_retries = idle_ticket ? LanIdleRetry::max_resends : 3u;

    {
        std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
        if (expected_generation && expected_generation != m_last_print_request.generation) return false;
        if (m_last_print_request.session != session || m_last_print_request.type == LastPrintRequestType::none) {
            return false;
        }
        if (!dev_id.empty() && !m_last_print_request.params.dev_id.empty() && m_last_print_request.params.dev_id != dev_id) {
            return false;
        }
        if (idle_ticket && (m_last_print_request.type != LastPrintRequestType::start_local_print ||
                            m_last_print_request.params.dev_id != dev_id))
            return false;
        if (m_last_print_request.retry_in_flight) {
            return true;
        }
        auto &last = m_last_print_request;
        auto &count = idle_ticket ? last.lan_retries : last.bmcu_retries;
        if (count >= max_retries || last.lan_retries + last.bmcu_retries >= LanIdleRetry::max_resends)
            return false;
        if (idle_ticket && last.bmcu_retries) return false;
        if (!idle_ticket && last.lan_retries) {
            previous_hash = last.lan_hash;
            fallback = print_start_watch().fallback_token(dev_id, previous_hash);
            if (!fallback) return false;
        }

        type = m_last_print_request.type;
        params = m_last_print_request.params;
        update_fn = m_last_print_request.update_fn;
        cancel_fn = m_last_print_request.cancel_fn;
        wait_fn = m_last_print_request.wait_fn;

        m_last_print_request.retry_in_flight = true;
        retry_count = ++count;
        generation = m_last_print_request.generation;
    }

    if (!update_fn) {
        update_fn = [](int, int, std::string) {};
    }
    if (!cancel_fn) {
        cancel_fn = [this]() { return m_retry_shutdown.load(std::memory_order_acquire); };
    }
    if (!wait_fn) {
        wait_fn = [](int, std::string) { return true; };
    }

    std::vector<std::thread> finished_threads;
    {
        std::lock_guard<std::mutex> lock(m_retry_threads_mutex);
        auto it = m_retry_workers.begin();
        while (it != m_retry_workers.end()) {
            if (it->done && it->done->load(std::memory_order_acquire)) {
                if (it->thread.joinable())
                    finished_threads.emplace_back(std::move(it->thread));
                it = m_retry_workers.erase(it);
            } else {
                ++it;
            }
        }

        auto done = std::make_shared<std::atomic<bool>>(false);
        RetryWorker worker;
        worker.done = done;
        worker.thread = std::thread([this, type, params, update_fn, cancel_fn, wait_fn, retry_count, generation, done, idle_ticket, session, max_retries, previous_hash, fallback]() mutable {
            BOOST_LOG_TRIVIAL(info)
                << "auto retry last print request attempt=" << retry_count
                << "/" << max_retries << ", dev_id=" << params.dev_id;

            for (int i = 0; i < 30 && !m_retry_shutdown.load(std::memory_order_acquire); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));

            auto still_current = [this, generation] {
                std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
                return !m_retry_shutdown.load(std::memory_order_acquire) &&
                       m_last_print_request.generation == generation &&
                       m_last_print_request.retry_in_flight;
            };
            bool invoke = still_current();

            if (idle_ticket && invoke) {
                std::string hash;
                try {
                    invoke = bbl_calc_md5(params.filename, hash) &&
                             lan_idle_retry().claim(idle_ticket, params.dev_id, hash);
                    if (invoke) {
                        std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
                        if (m_last_print_request.generation == generation)
                            m_last_print_request.lan_hash = hash;
                    }
                } catch (...) { invoke = false; }
                cancel_fn = [still_current, idle_ticket] {
                    return !still_current() || !lan_idle_retry().uploading_now(idle_ticket);
                };
            }
            if (fallback && invoke) {
                std::string hash;
                try {
                    invoke = bbl_calc_md5(params.filename, hash) && hash == previous_hash &&
                             print_start_watch().fallback_token(params.dev_id, hash) == fallback;
                } catch (...) { invoke = false; }
            }
            // Hashing may outlive this job. Never cancel a newer job's ticket.
            if (invoke && (runtime_session() != session || !still_current() || (idle_ticket && cancel_fn())))
                invoke = false;
            if (idle_ticket) {
                if (!invoke) lan_idle_retry().stop(idle_ticket);
                BOOST_LOG_TRIVIAL(info) << "LAN idle retry: final check=" << invoke;
            }
            if (invoke && (idle_ticket || fallback))
                print_start_watch().require_new_ack(params.dev_id);
            const int result = invoke ? invoke_print_request_untracked(type, params, update_fn, cancel_fn, wait_fn) : -1;
            if (idle_ticket && invoke) lan_idle_retry().retry_complete(idle_ticket, result == 0);

            BOOST_LOG_TRIVIAL(info)
                << "auto retry last print request result=" << result
                << ", attempt=" << retry_count
                << "/" << max_retries << ", dev_id=" << params.dev_id;
            {
                std::lock_guard<std::mutex> lock(m_last_print_request_mutex);
                if (m_last_print_request.generation == generation)
                    m_last_print_request.retry_in_flight = false;
            }
            done->store(true, std::memory_order_release);
        });
        m_retry_workers.emplace_back(std::move(worker));
    }

    for (std::thread& thread : finished_threads) {
        if (thread.joinable())
            thread.join();
    }

    return true;
}

void BBLPrinterAgent::set_cloud_agent(std::shared_ptr<ICloudServiceAgent> cloud)
{
    m_cloud_agent = cloud;
    // BBL DLL manages tokens internally, so this is just for interface compliance
}

// ============================================================================
// Communication
// ============================================================================

int BBLPrinterAgent::send_message(std::string dev_id, std::string json_str, int qos, int flag)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_send_message();
    if (func && agent) {
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_send_message_legacy>(func);
            return legacy_func(agent, dev_id, json_str, qos);
        }
        return func(agent, dev_id, json_str, qos, flag);
    }
    return -1;
}

int BBLPrinterAgent::connect_printer(std::string dev_id, std::string dev_ip, std::string username, std::string password, bool use_ssl)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_connect_printer();
    if (func && agent) {
        return func(agent, dev_id, dev_ip, username, password, use_ssl);
    }
    return -1;
}

int BBLPrinterAgent::disconnect_printer()
{
    lan_idle_retry().disconnected();
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_disconnect_printer();
    if (func && agent) {
        return func(agent);
    }
    return -1;
}

int BBLPrinterAgent::send_message_to_printer(std::string dev_id, std::string json_str, int qos, int flag)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_send_message_to_printer();
    if (func && agent) {
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_send_message_to_printer_legacy>(func);
            return legacy_func(agent, dev_id, json_str, qos);
        }
        return func(agent, dev_id, json_str, qos, flag);
    }
    return -1;
}

// ============================================================================
// Certificates
// ============================================================================

int BBLPrinterAgent::check_cert()
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_check_cert();
    if (func && agent) {
        return func(agent);
    }
    return -1;
}

void BBLPrinterAgent::install_device_cert(std::string dev_id, bool lan_only)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_install_device_cert();
    if (func && agent) {
        func(agent, dev_id, lan_only);
    }
}

// ============================================================================
// Discovery
// ============================================================================

bool BBLPrinterAgent::start_discovery(bool start, bool sending)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_start_discovery();
    if (func && agent) {
        return func(agent, start, sending);
    }
    return false;
}

// ============================================================================
// Binding
// ============================================================================

int BBLPrinterAgent::ping_bind(std::string ping_code)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_ping_bind();
    if (func && agent) {
        return func(agent, ping_code);
    }
    return -1;
}

int BBLPrinterAgent::bind_detect(std::string dev_ip, std::string sec_link, detectResult& detect)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_bind_detect();
    if (func && agent) {
        return func(agent, dev_ip, sec_link, detect);
    }
    return -1;
}

int BBLPrinterAgent::bind(std::string dev_ip, std::string dev_id, std::string dev_model, std::string sec_link, std::string timezone, bool improved, OnUpdateStatusFn update_fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_bind();
    if (func && agent) {
        return func(agent, dev_ip, dev_id, dev_model, sec_link, timezone, improved, update_fn);
    }
    return -1;
}

int BBLPrinterAgent::unbind(std::string dev_id)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_unbind();
    if (func && agent) {
        return func(agent, dev_id);
    }
    return -1;
}

int BBLPrinterAgent::request_bind_ticket(std::string* ticket)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_request_bind_ticket();
    if (func && agent) {
        return func(agent, ticket);
    }
    return -1;
}

int BBLPrinterAgent::get_hms_snapshot(std::string dev_id, std::string file_name, std::function<void(std::string, int)> callback)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto agent = plugin.get_agent();
    auto func = plugin.get_get_hms_snapshot();
    // dev_id/file_name are passed as lvalues to bind the plugin's std::string& params.
    // A null func (older plugin without this symbol) falls through to -1 so callers degrade gracefully.
    if (func && agent) {
        return func(agent, dev_id, file_name, callback);
    }
    return -1;
}

int BBLPrinterAgent::set_server_callback(OnServerErrFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_server_callback();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

// ============================================================================
// Machine Selection
// ============================================================================

std::string BBLPrinterAgent::get_user_selected_machine()
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_get_user_selected_machine();
    if (func && agent) {
        return func(agent);
    }
    return "";
}

int BBLPrinterAgent::set_user_selected_machine(std::string dev_id)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_user_selected_machine();
    if (func && agent) {
        return func(agent, dev_id);
    }
    return -1;
}

// ============================================================================
// Agent Information
// ============================================================================
AgentInfo BBLPrinterAgent::get_agent_info_static()
{
    return AgentInfo{BBL_PRINTER_AGENT_ID, "Bambu Lab", "", "Bambu Lab printer agent"};
}

// ============================================================================
// Print Job Operations
// ============================================================================

int BBLPrinterAgent::start_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn)
{
    const int result = invoke_print_request_untracked(LastPrintRequestType::start_print, params, update_fn, cancel_fn, wait_fn);
    if (result == 0) {
        remember_last_print_request(LastPrintRequestType::start_print, params, update_fn, cancel_fn, wait_fn);
    }
    return result;
}

int BBLPrinterAgent::start_local_print_with_record(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn)
{
    const int result = invoke_print_request_untracked(LastPrintRequestType::start_local_print_with_record, params, update_fn, cancel_fn, wait_fn);
    if (result == 0) {
        remember_last_print_request(LastPrintRequestType::start_local_print_with_record, params, update_fn, cancel_fn, wait_fn);
    }
    return result;
}

int BBLPrinterAgent::start_send_gcode_to_sdcard(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn, OnWaitFn wait_fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_start_send_gcode_to_sdcard();
    if (func && agent) {
        if (plugin.use_legacy_network()) {
            auto legacy_func = reinterpret_cast<func_start_send_gcode_to_sdcard_legacy>(func);
            auto legacy_params = BBLNetworkPlugin::as_legacy(params);
            return legacy_func(agent, legacy_params, update_fn, cancel_fn, wait_fn);
        }
        return func(agent, params, update_fn, cancel_fn, wait_fn);
    }
    return -1;
}

int BBLPrinterAgent::start_local_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    const int result = invoke_print_request_untracked(LastPrintRequestType::start_local_print, params, update_fn, cancel_fn, nullptr);
    if (result == 0) {
        remember_last_print_request(LastPrintRequestType::start_local_print, params, update_fn, cancel_fn, nullptr);
    }
    return result;
}

int BBLPrinterAgent::start_sdcard_print(PrintParams params, OnUpdateStatusFn update_fn, WasCancelledFn cancel_fn)
{
    const int result = invoke_print_request_untracked(LastPrintRequestType::start_sdcard_print, params, update_fn, cancel_fn, nullptr);
    if (result == 0) {
        remember_last_print_request(LastPrintRequestType::start_sdcard_print, params, update_fn, cancel_fn, nullptr);
    }
    return result;
}

// ============================================================================
// Callbacks
// ============================================================================

int BBLPrinterAgent::set_on_ssdp_msg_fn(OnMsgArrivedFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_ssdp_msg_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_printer_connected_fn(OnPrinterConnectedFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_printer_connected_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_subscribe_failure_fn(GetSubscribeFailureFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_subscribe_failure_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_message_fn(OnMessageFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_message_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_user_message_fn(OnMessageFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_user_message_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_local_connect_fn(OnLocalConnectedFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_local_connect_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_on_local_message_fn(OnMessageFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_on_local_message_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

int BBLPrinterAgent::set_queue_on_main_fn(QueueOnMainFn fn)
{
    auto& plugin = BBLNetworkPlugin::instance();
    auto module_lock = BBLNetworkPlugin::lock_module_for_call();
    auto agent = plugin.get_agent();
    auto func = plugin.get_set_queue_on_main_fn();
    if (func && agent) {
        return func(agent, fn);
    }
    return -1;
}

// ============================================================================
// Filament Operations
// ============================================================================

FilamentSyncMode BBLPrinterAgent::get_filament_sync_mode() const
{
    // BBL uses MQTT subscription for real-time filament updates
    return FilamentSyncMode::subscription;
}

} // namespace Slic3r
