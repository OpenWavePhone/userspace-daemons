# System power actions

Settings > General > Power options offers Restart and Shut down with a
confirmation prompt. These controls are no longer in Ocean's Quick Menu.
`powerd` owns `org.openwave.Power` on the system bus and authenticates the
supervised Ocean UID, PID and process start time against the protected
identity record written by the identity registrar. It also accepts the live managed Settings leader, authenticated
through appd's protected identity registry and administrator flag. Ordinary apps,
Settings child processes, arbitrary session-user processes and root command-line
callers cannot request a power action. Settings checks the supervised service
asynchronously, updates button availability when it disappears or returns, and
does not signal PID 1 or require root privileges.

The broker only calls `PowerOff` or `Reboot` on `org.freedesktop.login1` with
the non-interactive flag. logind asks PID 1 for the normal shutdown or reboot
transaction, service teardown, sync and unmount. The broker has no reboot
capability and does not execute shell commands. A manager that refuses the
request returns a retryable error.

Output goes to the journal; read it with `journalctl -u powerd`.

Guest acceptance
uses `scripts/test-openwave-boot.py --power reboot` with an explicitly selected
image/kernel; it clicks the actual Settings controls, verifies cancellation,
a second boot ID, and actual poweroff.
See [the recovery report](../../../docs/SETTINGS-POWER-UNINSTALL-RECOVERY.md) for artifacts
and the QEMU command.
