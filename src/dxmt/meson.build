dxmt_src = [
  'dxmt_format.cpp',
  'dxmt_names.cpp',
  'dxmt_command_queue.cpp',
  'dxmt_command.cpp',
  'dxmt_capture.cpp',
  'dxmt_info.cpp',
  'dxmt_device.cpp',
  'dxmt_buffer.cpp',
  'dxmt_texture.cpp',
  'dxmt_context.cpp',
  'dxmt_dynamic.cpp',
  'dxmt_staging.cpp',
  'dxmt_hud_state.cpp',
  'dxmt_allocation.cpp',
  'dxmt_presenter.cpp',
  'dxmt_sampler.cpp',
  'dxmt_resource_initializer.cpp',
  'dxmt_shader_cache.cpp',
  'dxmt_scaler.cpp',
  'dxmt_subresource.cpp',
  'dxmt_deptrack.cpp',
  'dxmt_counter.cpp',
  'dxmt_fence.cpp',
  'dxmt_keyed_mutex.cpp',
]
# gw2: my fork's sources, in a list of their own so upstream's list ends as upstream wrote it
dxmt_src += [
  'dxmt_gw2_stats.cpp',
  'dxmt_gw2_switches.cpp',
  'dxmt_compile_builder.cpp',
  'dxmt_compile_recipe.cpp',
  'dxmt_gw2_compile.cpp',
  'dxmt_gw2_present.cpp',
  'dxmt_gw2_cmds.cpp',
  'dxmt_gw2_setters.cpp', # gw2 (#365)
  'dxmt_gw2_timestamp.cpp',
  'dxmt_gw2_map.cpp',
  'dxmt_gw2_rebind.cpp',
  'dxmt_gw2_residency.cpp',
  'dxmt_gw2_residency_audit.cpp', # gw2 (#375)
  'dxmt_gw2_lifetime.cpp',
  'dxmt_gw2_recipe.cpp',
  'dxmt_gw2_warm.cpp',
  'dxmt_gw2_metal4.cpp',
  'dxmt_gw2_mtl4_queue.cpp',
  'dxmt_gw2_submission.cpp', # gw2 (#78)
  'dxmt_gw2_queue_setup.cpp', # gw2 (#312)
  'dxmt_gw2_mtl4_encoding.cpp',
  'dxmt_gw2_subsample.cpp', # gw2 (#56)
  'dxmt_gw2_deps.cpp', # gw2 (#132)
  'dxmt_gw2_present_fences.cpp', # gw2 (#353)
  'dxmt_gw2_cache_dir.cpp', # gw2 (#134)
  'dxmt_gw2_rp_opt.cpp', # gw2 (sl-on-mac)
  'dxmt_gw2_rp_opt_ctx.cpp', # gw2 (sl-on-mac)
]

dxmt_shaders = [
  'dxmt_command.metal'
]

dxmt_shaders_ir = metalir_generator.process(dxmt_shaders)

dxmt_shaders_lib = metallib_generator.process(dxmt_shaders_ir)

dxmt_shaders_header = hexdump_generator.process(dxmt_shaders_lib)

dxmt_lib = static_library('dxmt', dxmt_src, dxmt_shaders_header, dxmt_version,
  dependencies        : [ util_dep, airconv_forward_dep, winemetal_dep ],
  include_directories : [ dxmt_include_path ],
)

dxmt_dep = declare_dependency(
  link_with           : [ dxmt_lib ],
  include_directories : [ dxmt_include_path, include_directories('.') ],
)
