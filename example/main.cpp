#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_power_management.hpp>
#include <pthread.h>
#include <signal.h>

int main() {
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  // Block SIGINT before starting any threads so they inherit the mask.
  if (const auto error = pthread_sigmask(SIG_BLOCK, &signals, nullptr); error != 0) {
    std::cerr << "Failed to block SIGINT: " << std::strerror(error) << std::endl;
    return 1;
  }

  // Restore the default disposition after blocking SIGINT so sigwait can
  // receive it even if the parent ignored it.
  struct sigaction action{};
  action.sa_handler = SIG_DFL;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) != 0) {
    const auto error = errno;
    std::cerr << "Failed to restore the default SIGINT disposition: " << std::strerror(error) << std::endl;
    return 1;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
      time_source,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>(
      pqrs::cf::run_loop_thread::failure_policy::abort,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

#if 0
  {
    auto r = pqrs::osx::iokit_power_management::sleep();
    std::cout << "sleep " << r.to_string() << std::endl;
  }
#endif

  auto monitor = std::make_unique<pqrs::osx::iokit_power_management::monitor>(dispatcher,
                                                                              run_loop_thread);

  auto connection = monitor->connect({
      .system_will_sleep = [](auto kernel_port, auto notification_id, const auto& wait) {
        std::cout << "system_will_sleep" << std::endl;
        IOAllowPowerChange(kernel_port, notification_id);
        wait->notify();
      },
      .system_will_power_on = [] {
        std::cout << "system_will_power_on" << std::endl;
      },
      .system_has_powered_on = [] {
        std::cout << "system_has_powered_on" << std::endl;
      },
      .can_system_sleep = [](auto kernel_port, auto notification_id, const auto& wait) {
        std::cout << "can_system_sleep" << std::endl;
        IOAllowPowerChange(kernel_port, notification_id);
        wait->notify();
      },
      .system_will_not_sleep = [] {
        std::cout << "system_will_not_sleep" << std::endl;
      },
      .error_occurred = [](const auto& message) {
        std::cout << message << std::endl;
      },
  });

  monitor->async_start();

  int exit_status = 0;
  int received_signal;
  if (const auto error = sigwait(&signals, &received_signal); error != 0) {
    std::cerr << "Failed to wait for SIGINT: " << std::strerror(error) << std::endl;
    exit_status = 1;
  }

  // Deregister the monitor while its IOKit run loop is still running.
  monitor.reset();
  run_loop_thread->terminate();
  dispatcher->terminate();

  if (exit_status == 0) {
    std::cout << "finished" << std::endl;
  }
  return exit_status;
}
