# Local ESP-IDF I2C override

Copied from Espressif ESP-IDF v5.5.4, components/esp_driver_i2c. The upstream source SPDX headers are retained; the original component files are Apache-2.0 licensed.

## Local patches

- Reject empty custom operation lists before allocating command storage.
  Custom operations and multi-buffer writes require a buffer for nonzero transfers.

- HP SDA/SCL setup propagates each GPIO error before routing that pin.
  The host test `i2c_pin_setup` injects a failure at each step with pull-ups on and off.
  The PM lock name uses bounded formatting.

- `s_i2c_send_commands` shares one tick budget across command-semaphore waits,
  the completion event and the final NACK/bus-busy wait. A long receive no
  longer gets a fresh timeout for every FIFO command. Arithmetic is exercised
  by the `i2c_timeout_budget` host target, including tick wrap and infinite waits.

- `s_i2c_send_commands` polls the command semaphore and completion queue even when the tick budget is
  spent, so an already available hardware result is still accepted. The first synchronous hardware
  START (including a FIFO segment) checks that same deadline with local preemption disabled. If the
  budget expired before START, the driver reports that stage and releases the command semaphore
  without launching the transaction.

- `s_i2c_send_commands` also logs `pending_int`, `bus_busy` and the commands left on a
  software timeout (geolocator-i2c-3): a pending interrupt means this side was too slow to
  service the controller, no pending interrupt means the target never let the transfer progress.

- i2c_master.c:167-174 (a) adds a task-context helper that clears contains_read and read_len_static under the bus spinlock.
- i2c_master.c:690-691,1049-1050,1271-1272,1385-1386,1432-1433 (b) clears stale read metadata at transaction start, synchronous error recovery, bus reset, and before and after the probe operation.
- i2c_master.c:759-762,783-786 (c) returns from receive handling if the selected operation has a null data pointer, in both receive branches.

This addresses the HIL StoreProhibited crash (EXCVADDR=0) after a timed-out read: stale contains_read state can dispatch i2c_isr_receive_handler for a later probe from another task, whose START/STOP operation has null data.

A broader first attempt was withdrawn because it broke normal reads.

Before dropping this override on an ESP-IDF upgrade, verify both the stale-read
metadata fix and the shared command-wait budget in that release.
