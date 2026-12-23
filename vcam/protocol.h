#pragma once
// Shared by the camera component and its test. The Go app mirrors these values.
#include <stdint.h>
#define CB_CLSID_STR L"{7BCB582B-DD48-4AB8-9030-FE5692EE6010}"
#define CB_PIPE_NAME L"\\\\.\\pipe\\Camvoy.Camera.v1"
constexpr uint32_t kReqMagic = 0x51524243;   // "CBRQ"  component -> app: wanted size
constexpr uint32_t kFrameMagic = 0x52464243; // "CBFR"  app -> component: one NV12 picture
struct PipeHeader { uint32_t magic, width, height, extra; }; // extra: fps in a request, byte count in a frame
static_assert(sizeof(PipeHeader) == 16, "protocol");
