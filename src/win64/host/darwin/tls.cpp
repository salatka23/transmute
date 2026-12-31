#include "win64/host/darwin/tls.hpp"

#include <Network/Network.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "win64/runtime/core_foundation.hpp"
#include "win64/runtime/network_framework.hpp"
#include "win64/runtime/security_framework.hpp"

namespace transmute::win64::tls {

struct Stream::State {
    std::mutex mutex;
    std::condition_variable changed;
    nw_connection_t connection{};
    dispatch_queue_t queue{};
    bool ready{}, closed{}, eof{}, aborted{};
    Failure failure{Failure::None};
    Failure trust{Failure::None};       // set by the verify block
    std::string pending;                 // received, not yet consumed
    bool receiving{};
    unsigned sends{};                    // send completions outstanding
    Failure send_failure{Failure::None};

    ~State() {
        if (connection) nw_release(connection);
        if (queue) dispatch_release(queue);
    }
};

namespace {

using Clock = std::chrono::steady_clock;

Failure from_error(nw_error_t error, Failure trust) {
    if (!error) return Failure::Reset;
    const auto domain = nw_error_get_error_domain(error);
    const int code = nw_error_get_error_code(error);
    if (domain == nw_error_domain_dns) return Failure::Resolve;
    if (domain == nw_error_domain_tls) return trust != Failure::None ? trust : Failure::Handshake;
    switch (code) {
    case ECONNREFUSED: return Failure::Refused;
    case ENETUNREACH: case EHOSTUNREACH: case ENETDOWN: case EHOSTDOWN: return Failure::Unreachable;
    case ETIMEDOUT: return Failure::Timeout;
    case ECANCELED: return Failure::Aborted;
    default: return Failure::Reset;
    }
}

// Evaluate server trust, relaxing only the checks the caller ignores.
Failure evaluate(SecTrustRef trust, unsigned ignore) {
    for (int pass = 0; pass < 3; ++pass) {
        CFErrorRef error = nullptr;
        if (SecTrustEvaluateWithError(trust, &error)) return Failure::None;
        const auto code = error ? CFErrorGetCode(error) : errSecNotTrusted;
        if (error) CFRelease(error);
        if (code == errSecHostNameMismatch) {
            if (!(ignore & ignore_name)) return Failure::NameMismatch;
            // Re-evaluate the chain without a host name.
            SecPolicyRef policy = SecPolicyCreateSSL(true, nullptr);
            const auto status = SecTrustSetPolicies(trust, policy);
            CFRelease(policy);
            if (status != errSecSuccess) return Failure::NameMismatch;
            continue;
        }
        if (code == errSecCertificateExpired || code == errSecCertificateNotValidYet)
            return ignore & ignore_date ? Failure::None : Failure::Expired;
        return ignore & ignore_authority ? Failure::None : Failure::UnknownAuthority;
    }
    return Failure::UnknownAuthority;
}

bool wait(std::unique_lock<std::mutex>& lock, std::condition_variable& cv, unsigned timeout_ms,
          const auto& done) {
    if (!timeout_ms) {
        cv.wait(lock, done);
        return true;
    }
    return cv.wait_until(lock, Clock::now() + std::chrono::milliseconds(timeout_ms), done);
}

} // namespace

std::shared_ptr<Stream> Stream::connect(const std::string& host, std::uint16_t port, unsigned ignore,
                                        unsigned timeout_ms, Failure& failure) {
    auto state = std::make_shared<State>();
    state->queue = dispatch_queue_create("transmute.tls", DISPATCH_QUEUE_SERIAL);
    const auto service = std::to_string(port);
    nw_endpoint_t endpoint = nw_endpoint_create_host(host.c_str(), service.c_str());
    dispatch_queue_t queue = state->queue;
    std::weak_ptr<State> weak = state;
    nw_parameters_t parameters = nw_parameters_create_secure_tcp(^(nw_protocol_options_t options) {
        sec_protocol_options_t security = nw_tls_copy_sec_protocol_options(options);
        sec_protocol_options_set_verify_block(security,
            ^(sec_protocol_metadata_t, sec_trust_t trust, sec_protocol_verify_complete_t complete) {
                SecTrustRef reference = sec_trust_copy_ref(trust);
                const auto outcome = evaluate(reference, ignore);
                CFRelease(reference);
                if (auto s = weak.lock()) {
                    std::lock_guard lock(s->mutex);
                    s->trust = outcome;
                }
                complete(outcome == Failure::None);
            }, queue);
        sec_release(security);
    }, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    state->connection = nw_connection_create(endpoint, parameters);
    nw_release(endpoint);
    nw_release(parameters);
    nw_connection_set_queue(state->connection, state->queue);
    nw_connection_set_state_changed_handler(state->connection, ^(nw_connection_state_t value, nw_error_t error) {
        auto s = weak.lock();
        if (!s) return;
        std::lock_guard lock(s->mutex);
        if (value == nw_connection_state_ready) s->ready = true;
        else if (value == nw_connection_state_waiting || value == nw_connection_state_failed) {
            // Waiting means the path is unusable now; a blocking client fails.
            if (s->failure == Failure::None) s->failure = from_error(error, s->trust);
            s->closed = true;
        } else if (value == nw_connection_state_cancelled) {
            if (s->failure == Failure::None) s->failure = Failure::Aborted;
            s->closed = true;
        }
        s->changed.notify_all();
    });
    nw_connection_start(state->connection);
    std::unique_lock lock(state->mutex);
    const bool settled = wait(lock, state->changed, timeout_ms, [&] { return state->ready || state->closed; });
    if (!settled || !state->ready) {
        failure = settled ? state->failure : Failure::Timeout;
        lock.unlock();
        nw_connection_cancel(state->connection);
        return nullptr;
    }
    failure = Failure::None;
    std::shared_ptr<Stream> stream(new Stream());
    stream->state_ = std::move(state);
    return stream;
}

Stream::~Stream() {
    if (state_ && state_->connection) nw_connection_cancel(state_->connection);
}

void Stream::abort() {
    {
        std::lock_guard lock(state_->mutex);
        state_->aborted = true;
        state_->changed.notify_all();
    }
    nw_connection_cancel(state_->connection);
}

Failure Stream::send(const char* data, std::size_t size, unsigned timeout_ms) {
    auto state = state_;
    {
        std::lock_guard lock(state->mutex);
        if (state->aborted) return Failure::Aborted;
        if (state->closed) return state->failure == Failure::None ? Failure::Reset : state->failure;
        ++state->sends;
    }
    dispatch_data_t content = dispatch_data_create(data, size, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    nw_connection_send(state->connection, content, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, false, ^(nw_error_t error) {
        std::lock_guard lock(state->mutex);
        if (error && state->send_failure == Failure::None) state->send_failure = from_error(error, state->trust);
        --state->sends;
        state->changed.notify_all();
    });
    dispatch_release(content);
    std::unique_lock lock(state->mutex);
    if (!wait(lock, state->changed, timeout_ms, [&] { return !state->sends || state->aborted; }))
        return Failure::Timeout;
    if (state->aborted) return Failure::Aborted;
    return state->send_failure;
}

long Stream::receive(char* data, std::size_t size, unsigned timeout_ms, Failure& failure) {
    auto state = state_;
    std::unique_lock lock(state->mutex);
    failure = Failure::None;
    while (state->pending.empty() && !state->eof) {
        if (state->aborted) { failure = Failure::Aborted; return -1; }
        if (state->closed && !state->receiving) {
            failure = state->failure == Failure::None ? Failure::Reset : state->failure;
            return -1;
        }
        if (!state->receiving) {
            state->receiving = true;
            nw_connection_receive(state->connection, 1, 65536,
                ^(dispatch_data_t content, nw_content_context_t, bool complete, nw_error_t error) {
                    std::lock_guard guard(state->mutex);
                    if (content) {
                        dispatch_data_apply(content, ^bool(dispatch_data_t, size_t, const void* bytes, size_t count) {
                            state->pending.append(static_cast<const char*>(bytes), count);
                            return true;
                        });
                    }
                    if (complete) state->eof = true;
                    else if (error && !content) {
                        state->closed = true;
                        if (state->failure == Failure::None) state->failure = from_error(error, state->trust);
                    }
                    state->receiving = false;
                    state->changed.notify_all();
                });
        }
        if (!wait(lock, state->changed, timeout_ms, [&] {
                return !state->receiving || state->aborted; })) {
            failure = Failure::Timeout;
            return -1;
        }
    }
    const auto count = std::min(size, state->pending.size());
    std::memcpy(data, state->pending.data(), count);
    state->pending.erase(0, count);
    return static_cast<long>(count);
}

} // namespace transmute::win64::tls
