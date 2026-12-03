# RenHDrum

[RenHDrum](https://github.com/trzz1214/RenHDrum) by Three-Dola turns the game's HD rumble values into the audio a DualSense's
voice coils play over its cable. SuperWonders loads `renhdrum.dll` (Windows) or `librenhdrum.so` (Linux) from beside
the program at run time (`runtime/src/dualsense_haptics.cpp`) and uses its DualSense functions only; its ABI is 0.7+.

- `renhdrum.dll`: the project's own **v0.7.1** release asset, unmodified.
  SHA-256 `100dbc33489dfeb2a67c0196f192047e40890304b2694e7832d0965624171f45`
- `librenhdrum.so`: the project's own **v0.7.1** release asset, unmodified.
  SHA-256 `b9d51f7afb5a914b370093f78cec609bbf6c9b54f5def5e6aab682b43db4193e`
  (<https://github.com/trzz1214/RenHDrum/releases/tag/v0.7.1>, `SHA256SUMS`).
- `LICENSE-MIT`, `LICENSE-APACHE`, `NOTICE`: the project's, unmodified. Licensed MIT OR Apache-2.0.

To update it, replace `renhdrum.dll` / `librenhdrum.so` with the binaries of a newer 0.x release (>= 0.7.0; the program
checks `major == 0 && version >= 0x000700`) and change the SHA-256 hashes above. The build copies the host library next
to the program (`wonder.exe` / `wonder`).
