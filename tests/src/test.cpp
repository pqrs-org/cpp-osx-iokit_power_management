#include <IOKit/pwr_mgt/IOPMLib.h>
#include <atomic>
#include <boost/ut.hpp>
#include <thread>

// Only the monitor's native boundary is replaced. The dispatcher and CF run
// loop are real; no test can put the machine to sleep or veto a system sleep.
namespace native {
inline std::atomic<int> registrations{0}, deregistrations{0}, closes{0}, destroys{0}, allows{0}, cancels{0};
inline std::atomic<int> allows_at_close{0};
inline bool fail_registration = false;
inline bool fail_source = false;
inline IOServiceInterestCallback callback = nullptr;
inline void* refcon = nullptr;
inline CFRunLoopSourceRef source = nullptr;
inline io_connect_t register_power(void* context, IONotificationPortRef* port, IOServiceInterestCallback handler, io_object_t* notifier) {
  ++registrations;
  if (fail_registration) {
    return 0;
  }
  refcon = context;
  callback = handler;
  CFRunLoopSourceContext source_context{};
  source = CFRunLoopSourceCreate(kCFAllocatorDefault,
                                 0,
                                 &source_context);
  *port = reinterpret_cast<IONotificationPortRef>(source);
  *notifier = 456;
  return 123;
}
inline CFRunLoopSourceRef get_source(IONotificationPortRef) { return fail_source ? nullptr : source; }
inline IOReturn deregister(io_object_t*) {
  ++deregistrations;
  return kIOReturnSuccess;
}
inline kern_return_t close(io_connect_t) {
  allows_at_close = allows.load();
  ++closes;
  return KERN_SUCCESS;
}
inline void destroy(IONotificationPortRef) {
  ++destroys;
  CFRelease(source);
  source = nullptr;
}
inline IOReturn allow(io_connect_t, intptr_t) {
  ++allows;
  return kIOReturnSuccess;
}
inline IOReturn cancel(io_connect_t, intptr_t) {
  ++cancels;
  return kIOReturnSuccess;
}
} // namespace native
#define IORegisterForSystemPower native::register_power
#define IONotificationPortGetRunLoopSource native::get_source
#define IODeregisterForSystemPower native::deregister
#define IOServiceClose native::close
#define IONotificationPortDestroy native::destroy
#define IOAllowPowerChange native::allow
#define IOCancelPowerChange native::cancel
#include <pqrs/osx/iokit_power_management.hpp>
#undef IORegisterForSystemPower
#undef IONotificationPortGetRunLoopSource
#undef IODeregisterForSystemPower
#undef IOServiceClose
#undef IONotificationPortDestroy
#undef IOAllowPowerChange
#undef IOCancelPowerChange
#include <pqrs/thread_wait.hpp>
#include <utility>

// Test tasks own their dispatcher registration through the public client API.
class test_dispatcher_client final : public pqrs::dispatcher::dispatcher_client {
public:
  explicit test_dispatcher_client(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
  }
  using dispatcher_client::detach_from_dispatcher;

  ~test_dispatcher_client() override {
    detach_from_dispatcher();
  }
};

namespace {
auto make_components() {
  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);
  auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>();

  return std::tuple{time_source,
                    dispatcher,
                    run_loop_thread};
}
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;
  using namespace std::chrono_literals;

  using pending_response = pqrs::osx::iokit_power_management::detail::pending_power_response;
  using decision = pending_response::decision;

  "pending_power_response allows exactly once if no handler starts"_test = [] {
    int allow_count = 0;
    pending_response response(123,
                              456,
                              false,
                              3s, [&](auto kernel_port,
                                      auto notification_id) {
                                ++allow_count;
                                expect(kernel_port == 123);
                                expect(notification_id == 456);
                              });

    response.notify_wait();
    expect(response.get_wait()->wait_notice_for(0ms));
    expect(allow_count == 0_i);

    response.finish();
    expect(allow_count == 1_i);
    expect(!response.try_start_callback());
    expect(!response.decide(decision::allow));

    response.finish();
    expect(allow_count == 1_i);
  };

  "pending_power_response sends the first valid decision on finish"_test = [] {
    int allow_count = 0;
    int cancel_count = 0;
    pending_response response(
        123,
        456,
        true,
        3s,
        [&](auto,
            auto) {
          ++allow_count;
        },
        [&](auto,
            auto) {
          ++cancel_count;
        });

    expect(!response.decide(decision::cancel));
    expect(response.try_start_callback());
    expect(!response.try_start_callback());
    expect(!response.get_wait()->wait_notice_for(0ms));

    expect(response.decide(decision::cancel));
    expect(response.get_wait()->wait_notice_for(0ms));
    expect(!response.decide(decision::allow));
    expect(cancel_count == 0_i);
    response.finish();
    expect(allow_count == 0_i);
    expect(cancel_count == 1_i);
    expect(!response.decide(decision::cancel));
  };

  "pending_power_response rejects vetoes for system_will_sleep"_test = [] {
    int allow_count = 0;
    pending_response response(123,
                              456,
                              false,
                              3s, [&](auto,
                                      auto) {
                                ++allow_count;
                              });
    expect(response.try_start_callback());
    expect(!response.decide(decision::cancel));
    expect(response.decide(decision::allow));
    response.finish();
    expect(allow_count == 1_i);
  };

  "pending_power_response allows sleep when a selected handler misses its deadline"_test = [] {
    int allow_count = 0;
    pending_response response(123,
                              456,
                              true,
                              500ms, [&](auto,
                                         auto) {
                                ++allow_count;
                              });
    expect(response.try_start_callback());
    response.wait_for_decision();
    expect(!response.decide(decision::cancel));
    response.finish();
    expect(allow_count == 1_i);
    expect(!response.decide(decision::allow));
  };

  "pending_power_response allows when queued dispatcher callback is detached before running"_test = [] {
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    test_dispatcher_client blocker(dispatcher);
    test_dispatcher_client target(dispatcher);

    auto blocker_started = pqrs::make_thread_wait();
    auto release_blocker = pqrs::make_thread_wait();

    expect(blocker.enqueue_to_dispatcher([blocker_started, release_blocker] {
      blocker_started->notify();
      release_blocker->wait_notice();
    }));

    blocker_started->wait_notice();

    std::atomic<int> allow_count = 0;
    std::atomic<bool> callback_ran = false;

    auto response = std::make_shared<pqrs::osx::iokit_power_management::detail::pending_power_response>(
        123,
        456,
        false,
        3s,
        [&](auto kernel_port,
            auto notification_id) {
          ++allow_count;
          expect(kernel_port == 123);
          expect(notification_id == 456);
        });
    auto wait = response->get_wait();

    expect(target.enqueue_to_dispatcher([response, wait, &callback_ran] {
      callback_ran = true;

      if (response->try_start_callback()) {
        wait->notify();
      }
    }));

    target.detach_from_dispatcher();
    response->notify_wait();
    expect(wait->wait_notice_for(0ms));
    expect(allow_count.load() == 0_i);
    response->finish();

    release_blocker->notify();
    blocker.detach_from_dispatcher();

    expect(allow_count.load() == 1_i);
    expect(!callback_ran.load());
    expect(wait->wait_notice_for(0ms));

    dispatcher->terminate();
    dispatcher = nullptr;
  };

  using monitor = pqrs::osx::iokit_power_management::monitor;
  using make_error = pqrs::osx::iokit_power_management::make_error;

  "make rejects unavailable dispatchers and releases captures"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    auto capture = std::make_shared<int>(0);
    auto weak = std::weak_ptr(capture);
    dispatcher->terminate();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.system_will_power_on = [capture = std::move(capture)] {}}});
    expect(!result);
    expect(result.error() == make_error::dispatcher_unavailable);
    expect(weak.expired());
    dispatcher.reset();
    auto expired = monitor::make({.dispatcher = dispatcher,
                                  .run_loop_thread = run_loop_thread});
    expect(!expired);
    expect(expired.error() == make_error::dispatcher_unavailable);
    run_loop_thread->terminate();
  };

  "make automatically registers and destruction completes native cleanup"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto before = native::registrations.load();
    const auto closed = native::closes.load();
    const auto deregistered = native::deregistrations.load();
    const auto destroyed = native::destroys.load();
    auto capture = std::make_shared<int>(0);
    auto weak = std::weak_ptr(capture);
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.system_will_sleep = [capture = std::move(capture)](auto response) {
                                   static_cast<void>(response.allow());
                                 }}});
    expect(result.has_value());
    auto started = pqrs::make_thread_wait();
    run_loop_thread->enqueue(^{
      started->notify();
    });
    started->wait_notice();
    expect(native::registrations.load() == before + 1);
    result->reset();
    expect(weak.expired());
    expect(native::closes.load() == closed + 1);
    expect(native::deregistrations.load() == deregistered + 1);
    expect(native::destroys.load() == destroyed + 1);
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destruction waits for queued startup on a busy run loop"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    auto started = pqrs::make_thread_wait();
    auto release = pqrs::make_thread_wait();
    run_loop_thread->enqueue(^{
      started->notify();
      release->wait_notice();
    });
    started->wait_notice();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread});
    auto finished = pqrs::make_thread_wait();
    std::thread destroyer([&] {
      result->reset();
      finished->notify();
    });
    expect(!finished->wait_notice_for(30ms));
    release->notify();
    expect(finished->wait_notice_for(3s));
    destroyer.join();
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "make and destruction on the run loop cancel queued startup"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto before = native::registrations.load();
    auto finished = pqrs::make_thread_wait();
    auto dispatcher_copy = dispatcher;
    auto run_loop_copy = run_loop_thread;
    run_loop_thread->enqueue(^{
      auto result = monitor::make({.dispatcher = dispatcher_copy,
                                   .run_loop_thread = run_loop_copy});
      result->reset();
      finished->notify();
    });
    finished->wait_notice();
    run_loop_thread->terminate();
    expect(native::registrations.load() == before);
    dispatcher->terminate();
  };

  "registration failure is delivered to the installed handler"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    native::fail_registration = true;
    auto received = pqrs::make_thread_wait();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.error_occurred = [received](const auto& message) {
                                   expect(message.find("IORegisterForSystemPower") != std::string::npos);
                                   received->notify();
                                 }}});
    expect(result.has_value());
    expect(received->wait_notice_for(3s));
    result->reset();
    native::fail_registration = false;
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destruction releases a retained sleep response before closing the port"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto allowed = native::allows.load();
    const auto closed = native::closes.load();
    std::optional<monitor::sleep_response> response;
    auto received = pqrs::make_thread_wait();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.system_will_sleep = [&](auto value) {
                                   response = value;
                                   received->notify();
                                 }}});
    auto callback_finished = pqrs::make_thread_wait();
    run_loop_thread->enqueue(^{
      native::callback(native::refcon,
                       0,
                       kIOMessageSystemWillSleep,
                       reinterpret_cast<void*>(789));
      callback_finished->notify();
    });
    expect(received->wait_notice_for(3s));
    expect(native::allows.load() == allowed);
    result->reset();
    expect(callback_finished->wait_notice_for(0ms));
    expect(native::allows.load() == allowed + 1);
    expect(native::closes.load() == closed + 1);
    expect(native::allows_at_close.load() == allowed + 1);
    expect(!response->allow());
    expect(!response->cancel());
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "run loop source failure cleans partial registration"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto closed = native::closes.load();
    const auto destroyed = native::destroys.load();
    native::fail_source = true;
    auto received = pqrs::make_thread_wait();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.error_occurred = [received](const auto& message) {
                                   expect(message.find("IONotificationPortGetRunLoopSource") != std::string::npos);
                                   received->notify();
                                 }}});
    expect(result.has_value());
    expect(received->wait_notice_for(3s));
    result->reset();
    expect(native::closes.load() == closed + 1);
    expect(native::destroys.load() == destroyed + 1);
    native::fail_source = false;
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "destruction waits for an executing notification handler"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    auto received = pqrs::make_thread_wait();
    auto release = pqrs::make_thread_wait();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {.system_has_powered_on = [received, release] {
                                   received->notify();
                                   release->wait_notice();
                                 }}});
    run_loop_thread->enqueue(^{
      native::callback(native::refcon,
                       0,
                       kIOMessageSystemHasPoweredOn,
                       nullptr);
    });
    expect(received->wait_notice_for(3s));
    auto finished = pqrs::make_thread_wait();
    std::thread destroyer([&] {
      result->reset();
      finished->notify();
    });
    expect(!finished->wait_notice_for(30ms));
    release->notify();
    expect(finished->wait_notice_for(3s));
    destroyer.join();
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "sleep handlers preserve cancellation rules on the dispatcher"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto allowed = native::allows.load();
    const auto cancelled = native::cancels.load();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread,
                                 .handlers = {
                                     .system_will_sleep = [](auto response) {
                                       expect(!response.cancel());
                                       expect(response.allow());
                                       expect(!response.allow());
                                     },
                                     .can_system_sleep = [](auto response) {
                                       expect(response.cancel());
                                       expect(!response.cancel());
                                     },
                                 }});
    auto finished = pqrs::make_thread_wait();
    run_loop_thread->enqueue(^{
      native::callback(native::refcon,
                       0,
                       kIOMessageSystemWillSleep,
                       reinterpret_cast<void*>(1));
      native::callback(native::refcon,
                       0,
                       kIOMessageCanSystemSleep,
                       reinterpret_cast<void*>(2));
      finished->notify();
    });
    expect(finished->wait_notice_for(3s));
    expect(native::allows.load() == allowed + 1);
    expect(native::cancels.load() == cancelled + 1);
    result->reset();
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  "missing sleep handlers allow immediately and native cleanup works on the run loop"_test = [] {
    auto [time_source, dispatcher, run_loop_thread] = make_components();
    const auto allowed = native::allows.load();
    const auto closed = native::closes.load();
    auto result = monitor::make({.dispatcher = dispatcher,
                                 .run_loop_thread = run_loop_thread});
    auto state = &result;
    auto finished = pqrs::make_thread_wait();
    run_loop_thread->enqueue(^{
      native::callback(native::refcon,
                       0,
                       kIOMessageCanSystemSleep,
                       nullptr);
      (*state)->reset();
      finished->notify();
    });
    expect(finished->wait_notice_for(3s));
    expect(native::allows.load() == allowed + 1);
    expect(native::closes.load() == closed + 1);
    run_loop_thread->terminate();
    dispatcher->terminate();
  };

  return 0;
}
