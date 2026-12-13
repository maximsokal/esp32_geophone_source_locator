# PocketBeagle 2 production update follow-up

## Reproduced defects

- `apply_update()` verifies and runs the staged `pb2-start-pru.sh`. The installed `/usr/local/libexec/pb2-start-pru` can retain the old script. `pb2-storage.service` invokes that installed path at the next cold boot. The existing update fixture starts the worker directly and bypasses `ExecStartPre`.
- A second successful `apply_update()` overwrites the original persistent `backup/`. Two consecutive updates in an isolated copy of the real apply script reproduced the loss of the first app and firmware backup.

## Acceptance criteria

Verify the installed executable helper alongside the app and PRU ELF. Exercise a second boot from an offline PRU with the original staging removed. Preserve the original backup across successive updates and tests for interrupted apply and rollback. Verify that legacy journal entries remain recoverable and recorder admission still requires a verified commit.

The observed missing ESP32 USB SOF is tracked separately. The updater reproductions were executed without the physical board.
