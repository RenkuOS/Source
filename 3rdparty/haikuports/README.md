# RenkuOS recipes

HaikuPorts recipes RenkuOS needs before they are in HaikuPorts: newer
versions, or patches for hardware HaikuPorts does not build for yet. The
tree has the layout of HaikuPorts (`<category>/<port>/<port>-<version>.recipe`,
`patches/`, `additional-files/`), so a recipe builds with `haikuporter`
from a HaikuPorts checkout once its directory is copied in, and can go
upstream as it is.

| Port | Why |
| --- | --- |
| `dev-util/spirv-llvm-translator` | `LLVMSPIRVLib`, which Mesa's OpenCL C compiler (`mesa_clc`) links |
| `sys-devel/libclc` | the OpenCL C library `mesa_clc` compiles Mesa's internal kernels against |
| `sys-libs/libglvnd` | `BGLView` without flicker; dispatch without `__thread` on Haiku |
| `sys-libs/mesa` | Vulkan on the PowerVR GPU of the StarFive JH7110 (`powervr_jh7110` kernel driver), OpenGL on Vulkan through Zink |

Mesa's PowerVR (`imagination`) Vulkan driver precompiles its internal
shaders with `mesa_clc`, which needs both.
