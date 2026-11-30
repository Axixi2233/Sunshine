# Tailcat remote play development

Use `build-native.ps1` from PowerShell on Windows to build both native runtimes from the pinned Tailcat checkout. Go dependencies and build caches use `G:\codexTools\tailcat-build` by default. The tool accepts explicit Go, MSYS2, NDK, source, cache and output paths.

```powershell
./tools/tailcat/build-native.ps1 -Target Windows -Test
./tools/tailcat/build-native.ps1 -Target Android -Test
```

The Windows target builds `cmake-build-tailcat/windows-amd64/libtailcat.dll` with MSYS2 UCRT64. With `-Test`, it runs Tailcat's native ABI smoke test and the upstream C API integration tests. To include the runtime in a StarCore Windows package, set `SUNSHINE_TAILCAT_DIR` to the directory containing the DLL, `LICENSE.tailcat`, and `LICENSE.go-qrcode`.

The Android target builds `cmake-build-tailcat/android/arm64-v8a/libtailcat.so` with the NDK pinned by Moonlight Android. It adds a small native interface using Go's build overlay. Moonlight supplies its default network's addresses through Android's public connectivity API so Tailcat can discover IPv6 paths from inside the app sandbox. Moonlight Android packages the arm64 library from `app/src/main/jniLibs/arm64-v8a/libtailcat.so`. When rebuilding the library, copy the new binary to that path before building the APK. With `-Test`, the target also builds an Android executable for the native ABI smoke test. On an arm64 test device, run that executable with the library's directory in `LD_LIBRARY_PATH`.

## Integration contract

- Ordinary starts, including manual WAN addresses, keep using the existing GameStream transport. Only an explicit remote play action selects Tailcat.
- The Tailcat destination ports use Sunshine's configured GameStream base port and the existing channel offsets. The bridge must route HTTP, HTTPS, RTSP and every negotiated UDP channel while preserving the paired Sunshine certificate and per-flow datagram boundaries.
- A Tailcat UDP write accepts up to 1232 bytes. The initial remote profile uses a 1024-byte negotiated video packet setting to leave room for GameStream headers. Verify maximum datagram sizes for the other channels independently.
- Treat Tailcat address strings and private keys as secrets. Keep Tailcat peer authorization and GameStream device authorization enabled when connecting the bridges to the applications.

## Bind an existing Moonlight host

1. Package the Windows runtime with `SUNSHINE_TAILCAT_DIR`, or place its DLL beside the development `sunshine.exe`. Build Moonlight with the Android Tailcat library.
2. Pair Moonlight with StarCore星核 once through the ordinary GameStream PIN flow. **Remote Play** is enabled by default on Windows. Use **Save and restart** on the Remote Play page to apply changes, including an optional DERP map URL.
3. On the StarCore星核 **Remote Play** page, create an invitation. In Moonlight, open the paired host's **Remote Play** dialog to scan or paste it. An invitation expires after five minutes. Each invitation binds one Tailcat device identity.
4. Reopen **Remote Play** and select **Start**. The Android binding is private to the app and excluded from backups. StarCore星核 stores its identity and device permissions across restarts.
5. Revoke access on the StarCore星核 **Remote Play** page. Moonlight reports a confirmed revocation during its next connection attempt. **Unbind** in Moonlight removes the local remote binding. Existing GameStream PIN pairing is separate.

## Legacy bridge development

The standalone bridge remains available for transport diagnostics with a fixed public-key allowlist. Its raw address uses the earlier experimental Moonlight workflow. Sunshine's GameStream services must accept IPv4 loopback connections. With a custom Sunshine base port, pass the same number as `-base-port`. Omit `-derp-map-url` to use Tailcat's default map.

   ```powershell
   .\cmake-build-tailcat\windows-amd64\tailcat-sunshine-host.exe -allow 'nodekey:DEVICE_PUBLIC_KEY' -base-port 47989
   ```

The bound Moonlight client runs bounded path discovery and keeps its Tailcat client when moving from the application list into the stream. If direct discovery does not succeed in the startup window, the connection can still use DERP.

The host uses its own userspace Tailcat server and only forwards the GameStream ports to loopback. The Android Debug bridge lives for one stream. GameStream TLS still checks the paired host certificate. This trial targets one device and one session, with a single local source per UDP channel. Android devices and the host bridge should use unique, reachable GameStream port mappings. USB/IP stays disabled in a Tailcat session.

Moonlight's full performance overlay shows the observed peer address for direct paths. For a relayed path it shows the DERP region, and it shows the relay hostname or IP when that region identifies a single server.

For a crossover check, first verify TCP/UDP with `-Test` on Windows, then switch the paired Android device to a separate network. Check application discovery, RTSP start, audio, video, control and teardown. Keep the bridge enabled only during the trial; production device management and DERP configuration belong in the Sunshine UI.

The Windows-to-Android transport test uses a loopback DERP, a temporary ADB reverse port, and TCP/UDP echo services. It disables direct UDP in the test host process and checks that path discovery reports the relay. It then exercises the GameStream channels on the same client, including after reopening it. Build the Moonlight Debug APK first, then run the following from Sunshine. The test runs outside the installed Moonlight app and removes its temporary files and port when it exits.

```powershell
./tools/tailcat/verify-android.ps1 -Device '<serial from adb devices>'
```

For a live host check, set `TAILCAT_SMOKE_SUNSHINE_PORT` to the isolated instance's GameStream base port and `TAILCAT_SMOKE_SUNSHINE_CERT` to its public `cacert.pem`. The Windows `-Test` target then checks real GameStream discovery, rejection of pairing through Tailcat, and rejection of an unpaired GameStream client admitted by Tailcat.

To exercise the installed app with a local test DERP over ADB, remove any ADB reverse mappings used for pairing before opening Remote play. The Android bridge binds the GameStream ports itself. Keep only the DERP mapping, then select Desktop from the remote application list. Check for `CLIENT CONNECTED` in Sunshine and a rendered frame in Android's decoder log. This setup verifies the relay path without depending on NAT behavior.
