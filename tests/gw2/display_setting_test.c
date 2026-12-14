// gw2-test: pure
// gw2-build: clang -std=gnu2x -ftrivial-auto-var-init=pattern -DDXMT_NATIVE=1 -Isrc/nativemetal -Isrc/winemetal tests/gw2/display_setting_test.c src/winemetal/winemetal_thunks.c -o $OUT

#include "winemetal_thunks.h"
#include <wineunixlib.h>
#include <assert.h>

static bool attached;

NTSTATUS
wmt_native_dispatch(enum WMTCall call, void *params) {
  if (call == WMTCall_WMTQueryDisplaySetting) {
    struct unixcall_query_display_setting *query = params;
    query->ret = false;
    return NTSTATUS_SUCCESS;
  }

  assert(call == WMTCall_WMTQueryDisplaySettingForLayer);
  struct unixcall_query_display_setting_for_layer *query = params;
  query->version = 0;
  if (attached) {
    query->version = 7;
    query->colorspace = WMTColorSpaceHDR10;
    query->edr_value = (struct WMTEDRValue){2.5f, 4.f};
    ((struct WMTHDRMetadata *)query->hdr_metadata.ptr)->max_content_light_level = 1000;
  }
  return NTSTATUS_SUCCESS;
}

int
main(void) {
  uint64_t version;
  enum WMTColorSpace space;
  struct WMTEDRValue edr;
  struct WMTHDRMetadata hdr = {};
  for (int i = 0; i < 4; ++i) {
    attached = i == 2;
    WMTQueryDisplaySettingForLayer(1, &version, &space, &hdr, &edr);
    if (attached) {
      assert(version == 7 && space == WMTColorSpaceHDR10);
      assert(edr.maximum_edr_color_component_value == 2.5f);
      assert(edr.maximum_potential_edr_color_component_value == 4.f);
      assert(hdr.max_content_light_level == 1000);
    } else {
      assert(version == 0 && space == WMTColorSpaceSRGB);
      assert(edr.maximum_edr_color_component_value == 1.f);
      assert(edr.maximum_potential_edr_color_component_value == 1.f);
    }
  }
  assert(!WMTQueryDisplaySetting(1, &space, &hdr));
  assert(space == WMTColorSpaceSRGB);
}
