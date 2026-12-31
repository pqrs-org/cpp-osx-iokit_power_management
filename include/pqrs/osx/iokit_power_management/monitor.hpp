#pragma once

#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_return.hpp>
#include <pqrs/osx/kern_return.hpp>
#include <pqrs/thread_wait.hpp>
#include <string>
#include <utility>

namespace pqrs::osx::iokit_power_management {

namespace detail {
// The dispatcher selects a decision. Only the IOKit run loop sends it, so
// the response is serialized with deregistration and closing the port.
class pending_power_response final {
public:
  enum class decision { allow,
                        cancel };
  using power_change_function = std::function<void(io_connect_t,
                                                   intptr_t)>;

  pending_power_response(
      io_connect_t kernel_port,
      intptr_t notification_id,
      bool can_cancel,
      std::chrono::steady_clock::duration timeout,
      power_change_function allow_power_change = [](auto port,
                                                    auto id) {
        IOAllowPowerChange(port,
                           id);
      },
      power_change_function cancel_power_change = [](auto port,
                                                     auto id) {
        IOCancelPowerChange(port,
                            id);
      })
      : kernel_port_(kernel_port),
        notification_id_(notification_id),
        can_cancel_(can_cancel),
        deadline_(std::chrono::steady_clock::now() + timeout),
        allow_power_change_(std::move(allow_power_change)),
        cancel_power_change_(std::move(cancel_power_change)) {
  }

  [[nodiscard]] bool try_start_callback() {
    std::lock_guard lock(mutex_);
    if (closed_ || callback_started_ || std::chrono::steady_clock::now() >= deadline_) {
      return false;
    }

    callback_started_ = true;
    return true;
  }

  [[nodiscard]] bool decide(decision value) {
    {
      std::lock_guard lock(mutex_);
      if (closed_ || !callback_started_ || decision_ ||
          std::chrono::steady_clock::now() >= deadline_ ||
          (value == decision::cancel && !can_cancel_)) {
        return false;
      }
      decision_ = value;
    }

    notify_wait();
    return true;
  }

  // Finish on the run loop before it can stop the monitor. Close the response
  // first so a retained handle cannot submit a late or duplicate decision.
  void finish() {
    decision value;
    {
      std::lock_guard lock(mutex_);
      if (closed_) {
        return;
      }
      closed_ = true;
      value = decision_.value_or(decision::allow);
    }

    if (value == decision::cancel) {
      cancel_power_change_(kernel_port_,
                           notification_id_);
    } else {
      allow_power_change_(kernel_port_,
                          notification_id_);
    }
  }

  void wait_for_decision() {
    (void)wait_->wait_notice_for(deadline_ - std::chrono::steady_clock::now());
  }

  [[nodiscard]] not_null_shared_ptr_t<thread_wait> get_wait() const {
    return wait_;
  }

  void notify_wait() {
    wait_->notify();
  }

private:
  io_connect_t kernel_port_;
  intptr_t notification_id_;
  bool can_cancel_;
  std::chrono::steady_clock::time_point deadline_;
  power_change_function allow_power_change_;
  power_change_function cancel_power_change_;
  not_null_shared_ptr_t<thread_wait> wait_{make_thread_wait()};
  std::mutex mutex_;
  std::optional<decision> decision_;
  bool callback_started_{false};
  bool closed_{false};
};
} // namespace detail

enum class make_error {
  dispatcher_unavailable,
};

[[nodiscard]] inline const char* _Nonnull make_error_message(make_error error) noexcept {
  switch (error) {
    case make_error::dispatcher_unavailable:
      return "dispatcher is unavailable";
  }
  return "unknown make error";
}

class monitor final : dispatcher::dispatcher_client {
private:
  // Keep the guard first so member initialization failures also detach.
  pqrs::dispatcher::dispatcher_client_constructor_exception_guard dispatcher_client_constructor_exception_guard_{*this};

  class lifetime final {};

public:
  static constexpr auto sleep_prevention_wait_timeout = std::chrono::seconds(30);
  // A handler may copy this response to answer later. The return value
  // indicates whether its decision was accepted for delivery to IOKit.
  class sleep_response final {
  public:
    [[nodiscard]] bool allow() const {
      return response_ && response_->decide(detail::pending_power_response::decision::allow);
    }

    [[nodiscard]] bool cancel() const {
      return response_ && response_->decide(detail::pending_power_response::decision::cancel);
    }

  private:
    friend class monitor;

    explicit sleep_response(std::shared_ptr<detail::pending_power_response> response)
        : response_(std::move(response)) {
    }

    std::shared_ptr<detail::pending_power_response> response_;
  };

  using sleep_prevention_handler = std::function<void(sleep_response)>;

  struct handlers final {
    sleep_prevention_handler system_will_sleep;
    std::function<void()> system_will_power_on;
    std::function<void()> system_has_powered_on;
    sleep_prevention_handler can_system_sleep;
    std::function<void()> system_will_not_sleep;
    std::function<void(const std::string&)> error_occurred;
  };

  struct make_parameters final {
    // Keep the dispatcher and run loop running until monitor destruction finishes.
    std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher;
    not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread;
    monitor::handlers handlers{};
  };

  // Install one handler group and automatically queue IOKit registration.
  // Registration failures are reported through error_occurred.
  // Handlers run on the dispatcher and must not throw or destroy this monitor
  // directly. Defer destruction until the handler returns. Notifications may
  // arrive before make returns; create and assign on the dispatcher if a
  // handler accesses its owner. Allocation failures may throw.
  // A sleep handler may retain its response: allow() accepts either event;
  // cancel() rejects can_system_sleep. Missing handlers, timeout and destruction
  // allow sleep. Late or duplicate decisions return false.
  //
  // Inject the run loop to avoid repeatedly creating cf::run_loop_thread:
  // on macOS 26, its startup may rarely fail under heavy load and terminate
  // the process. Destroy this monitor before terminating the injected run loop.
  [[nodiscard]] static std::expected<std::unique_ptr<monitor>, make_error> make(make_parameters parameters) {
    auto dispatcher = parameters.dispatcher.lock();
    if (!dispatcher) {
      return std::unexpected(make_error::dispatcher_unavailable);
    }
    auto result = std::unique_ptr<monitor>(new monitor(dispatcher,
                                                       std::move(parameters.run_loop_thread),
                                                       std::move(parameters.handlers)));
    if (!result->attached()) {
      return std::unexpected(make_error::dispatcher_unavailable);
    }
    auto state = result.get();
    // Destruction on this run loop may happen before the startup block runs.
    // The weak token lets that block return without touching the destroyed owner.
    auto weak_lifetime = std::weak_ptr<lifetime>(state->lifetime_);
    state->startup_enqueued_ = true;
    state->run_loop_thread_->enqueue(^{
      if (weak_lifetime.lock()) {
        state->start();
      }
    });
    return result;
  }

  monitor(const monitor&) = delete;

  // Cancel queued notifications, wait for an executing handler, release pending
  // sleep responses, then wait for native deregistration and port destruction.
  ~monitor() override {
    detach_from_dispatcher();
    wake_pending_power_response();
    lifetime_.reset();

    if (startup_enqueued_) {
      if (CFRunLoopGetCurrent() == run_loop_thread_->get_run_loop()) {
        cleanup_registration();
      } else {
        auto wait = make_thread_wait();
        run_loop_thread_->enqueue(^{
          cleanup_registration();
          wait->notify();
        });
        wait->wait_notice();
      }
    }
  }

private:
  monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
          not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
          handlers callbacks)
      : dispatcher_client(weak_dispatcher),
        callbacks_(std::move(callbacks)),
        run_loop_thread_(std::move(run_loop_thread)) {
    dispatcher_client_constructor_exception_guard_.initialize();
  }

  using pending_power_response_ptr = not_null_shared_ptr_t<detail::pending_power_response>;

  using sleep_handler_member = sleep_prevention_handler handlers::*;

  template <auto Member, typename... Args>
  void enqueue_notification(Args... args) {
    enqueue_to_dispatcher([this, ... args = std::move(args)] {
      if (const auto& callback = callbacks_.*Member) {
        callback(args...);
      }
    });
  }

  void wake_pending_power_response() {
    std::shared_ptr<detail::pending_power_response> response;
    {
      std::lock_guard lock(pending_power_response_mutex_);
      response = std::exchange(pending_power_response_,
                               nullptr);
    }
    if (response) {
      // The run loop wakes and finishes the response before deregistration.
      response->notify_wait();
    }
  }

  void handle_sleep_prevention_message(sleep_handler_member _Nonnull handler,
                                       void* _Nullable message_argument) {
    auto notification_id = reinterpret_cast<intptr_t>(message_argument);
    auto kernel_port = kernel_port_;

    const bool can_cancel = handler == &handlers::can_system_sleep;
    if (!(callbacks_.*handler)) {
      IOAllowPowerChange(kernel_port,
                         notification_id);
      return;
    }

    pending_power_response_ptr response = std::make_shared<detail::pending_power_response>(
        kernel_port,
        notification_id,
        can_cancel,
        sleep_prevention_wait_timeout);

    {
      std::lock_guard<std::mutex> lock(pending_power_response_mutex_);
      pending_power_response_ = response.get();
    }

    if (enqueue_to_dispatcher([this, handler, response] {
          if (response->try_start_callback()) {
            (callbacks_.*handler)(sleep_response{response.get()});
          }
        })) {
      // Stop blocking the IOKit power callback after the expected response window.
      response->wait_for_decision();
    }

    // Always finish the response before deregistering the monitor.
    response->finish();

    {
      std::lock_guard<std::mutex> lock(pending_power_response_mutex_);
      pending_power_response_.reset();
    }
  }

  // This method is executed in run_loop_thread_.
  void start() {
    kernel_port_ = IORegisterForSystemPower(
        reinterpret_cast<void*>(this),
        &notification_port_,
        [](void* refcon,
           io_service_t service,
           uint32_t message_type,
           void* message_argument) {
          auto self = reinterpret_cast<monitor*>(refcon);
          if (self) {
            self->callback(message_type,
                           message_argument);
          }
        },
        &notifier_);
    if (!kernel_port_) {
      enqueue_notification<&handlers::error_occurred>(std::string("IORegisterForSystemPower is failed."));
      return;
    }

    if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
      run_loop_thread_->add_source(loop_source);
    } else {
      cleanup_registration();

      enqueue_notification<&handlers::error_occurred>(std::string("IONotificationPortGetRunLoopSource is failed."));
      return;
    }
  }

  // This method must be executed in run_loop_thread_.
  void cleanup_registration() {
    if (notifier_) {
      iokit_return r = IODeregisterForSystemPower(&notifier_);
      if (!r) {
        enqueue_notification<&handlers::error_occurred>(std::string("IODeregisterForSystemPower is failed: ") + r.to_string());
      }

      notifier_ = IO_OBJECT_NULL;
    }

    if (kernel_port_) {
      kern_return r = IOServiceClose(kernel_port_);
      if (!r) {
        enqueue_notification<&handlers::error_occurred>(std::string("IOServiceClose is failed: ") + r.to_string());
      }

      kernel_port_ = 0;
    }

    if (notification_port_) {
      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread_->remove_source(loop_source);
      }

      IONotificationPortDestroy(notification_port_);
      notification_port_ = nullptr;
    }
  }

  void callback(uint32_t message_type,
                void* _Nullable message_argument) {
    switch (message_type) {
      case kIOMessageSystemWillSleep:
        handle_sleep_prevention_message(&handlers::system_will_sleep,
                                        message_argument);
        break;

      case kIOMessageSystemWillPowerOn:
        enqueue_notification<&handlers::system_will_power_on>();
        break;

      case kIOMessageSystemHasPoweredOn:
        enqueue_notification<&handlers::system_has_powered_on>();
        break;

      case kIOMessageCanSystemSleep:
        handle_sleep_prevention_message(&handlers::can_system_sleep,
                                        message_argument);
        break;

      case kIOMessageSystemWillNotSleep:
        enqueue_notification<&handlers::system_will_not_sleep>();
        break;
    }
  }

  const handlers callbacks_;

  not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread_;

  std::shared_ptr<lifetime> lifetime_{std::make_shared<lifetime>()};
  bool startup_enqueued_{false};
  std::mutex pending_power_response_mutex_;
  // Power callbacks run serially on the injected run loop without nesting.
  // Each callback finishes its response before the next callback can start.
  std::shared_ptr<detail::pending_power_response> pending_power_response_;

  IONotificationPortRef _Nullable notification_port_{nullptr};
  io_connect_t kernel_port_{0};
  io_object_t notifier_{IO_OBJECT_NULL};
};

} // namespace pqrs::osx::iokit_power_management
