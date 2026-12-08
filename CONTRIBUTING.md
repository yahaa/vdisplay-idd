# Contributing to vdisplay-idd

Thank you for your interest in contributing to **vdisplay-idd**!

## Development Workflow

1. Fork this repository and create a feature branch from `main`.
2. Keep changes focused, minimal, and free of external dependencies outside the Windows SDK / WDK and C++17 standard library.
3. Verify your changes build cleanly with zero warnings (`/W4`) for both `x64` and `arm64`:

   ```powershell
   pwsh -File driver\build.ps1 -Arch x64
   pwsh -File driver\build.ps1 -Arch arm64
   ```

4. Open a pull request against `main` with a clear description of the change and how it was tested.

## Security & Driver Stability

Because `vdisplay-idd` installs a UMDF2 display driver and modifies PnP device state, please verify:

- No unvalidated IOCTL buffer sizes or pointer dereferences.
- No lock inversion between `m_OpMutex`, `m_StateMutex`, and `IddCx` callbacks.
- No network access, telemetry, or privilege escalation paths.

If you discover a security issue, please open a GitHub Security Advisory or contact the maintainer directly before public disclosure.

## License

By contributing to `vdisplay-idd`, you agree that your contributions will be licensed under the [MIT License](LICENSE).
