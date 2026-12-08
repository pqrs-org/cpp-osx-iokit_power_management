[![Build Status](https://github.com/pqrs-org/cpp-osx-iokit_power_management/workflows/CI/badge.svg)](https://github.com/pqrs-org/cpp-osx-iokit_power_management/actions)
[![License](https://img.shields.io/badge/license-Boost%20Software%20License-blue.svg)](https://github.com/pqrs-org/cpp-osx-iokit_power_management/blob/main/LICENSE.md)

# cpp-osx-iokit_power_management

A wrapper class of IOPMLib.

## Requirements

cpp-osx-iokit_power_management depends the following classes.

- [pqrs::cf::run_loop_thread](https://github.com/pqrs-org/cpp-cf-run_loop_thread)
- [pqrs::dispatcher](https://github.com/pqrs-org/cpp-dispatcher)
- [pqrs::gsl](https://github.com/pqrs-org/cpp-gsl)
- [pqrs::osx::iokit_return](https://github.com/pqrs-org/cpp-osx-iokit_return)
- [pqrs::osx::kern_return](https://github.com/pqrs-org/cpp-osx-kern_return)
- [pqrs::signal_slot](https://github.com/pqrs-org/cpp-signal_slot)

## Install

Copy `include/pqrs` and `vendor/vendor/include` directories into your include directory.

## Refreshing vendored dependencies

Run the following command from the repository root.

```shell
make -C vendor update
```
