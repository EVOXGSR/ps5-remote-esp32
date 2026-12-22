# Changelog

All notable changes to this project. Versions follow [Semantic Versioning](https://semver.org).

## 1.0.1 - 2026-12-22

### Fixed

- **Restore lost macros:** a macro that runs another one (`macro:<name>`) was skipped when the other macro came later in the backup file. The order no longer matters.
- **Import could overwrite a macro:** when the name entered for an imported macro was too long, the name in the file was used instead and an existing macro with that name was replaced without asking. Invalid names are now rejected.
- **HTTP API:** `/api/start` ran the default start macro when the given macro name was too long. It now returns an error. `/api/record/stop` with an invalid name also returns an error and keeps recording.
- **Network connections:** with several browsers open, the web server could use up all sockets, leaving none for MQTT, console detection, ping and the jailbreak port check. The limit is now 16 instead of 10.
- **Macro editor:** *Save* and *Close* line up with the name field when creating or renaming a macro, and the empty strip at the bottom of a new macro is gone.
- **Restart message:** after a factory reset the progress line said that the console was being turned on. It now gives the right reason, also after a restart, Wi-Fi change or firmware update.

### Changed

- Release notes are taken from this changelog.

## 1.0.0 - 2026-12-21

First release.

- Turns a PlayStation 5 on from fully off over Bluetooth
- Bluetooth Classic keyboard with recordable macros, including separate steps for a console that is already jailbroken
- Web UI, HTTP API and Home Assistant integration (MQTT discovery)
- Backup and restore, firmware update over Wi-Fi, device log
