# Third-Party Notices

This project builds upon and references the following open-source components:

1. **MFGAdaUnlock-RenoDx** (MIT License)
   - Repository: https://github.com/mavismmg/MFGAdaUnlock-RenoDx
   - Usage: Core Frame Warp math (`frame_warp_math.hpp`), NGX parameter container (`nr_parameters.hpp`), Raw Input capture (`frame_warp_input.hpp`), NVIDIA Reflex 2 Latewarp D3D12 runtime host & HLSL compute shaders (`frame_warp_runtime.hpp`), and companion call-forwarding shim architecture (`fw_shim.cpp`), stripped of ReShade/ImGui dependencies and hardened for standalone DXGI proxy execution.

2. **reflex2-framewarp-reshade** by chasmlol (MIT License)
   - Usage: Mouse-to-camera sensitivity and input lag calibration methodology inherited via MFGAdaUnlock-RenoDx.

3. **Microsoft Detours** (MIT License)
   - Repository: https://github.com/microsoft/Detours
   - Usage: Thread-safe x64 API/vtable hooking (`third_party/Detours`).

4. **NVIDIA Streamline SDK** (MIT License) & **NVIDIA DLSS / NGX SDK Headers**
   - Repositories: https://github.com/NVIDIA-RTX/Streamline, https://github.com/NVIDIA/DLSS
   - Usage: Public C++ ABI headers for read-only observation of Streamline constants/tags/PCL markers and NGX Frame Generation parameters (`third_party/Streamline`, `third_party/DLSS`).
   - No NVIDIA proprietary binary (`nvngx_latewarp.dll`, etc.) is redistributed in this repository; the runtime is loaded directly from the game's own signed `Streamline\nvngx_latewarp.dll`.
