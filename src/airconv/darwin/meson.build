native_llvm_path = get_option('native_llvm_path')

if not native_llvm_path.startswith('/')
  # Meson only allows relative include paths in case the toolchains are located inside
  # of the project source root, so handle that here.
  llvm_include_path_darwin = include_directories(join_paths('../../..', native_llvm_path, 'include'))
  native_llvm_path = join_paths(meson.project_source_root(), native_llvm_path)
else
  llvm_include_path_darwin = include_directories(join_paths(native_llvm_path, 'include'))
endif

llvm_ld_flags_darwin = [
  '-L'+join_paths(native_llvm_path, 'lib'),
  '-lm', '-lz', '-lcurses', '-lxml2'
]

if native_llvm_path.startswith('/usr/local/opt') or native_llvm_path.startswith('/opt/homebrew/opt')
  homebrew_prefix = native_llvm_path.startswith('/opt/homebrew/opt') ? '/opt/homebrew' : '/usr/local'
  llvm_ld_flags_darwin = [
    llvm_ld_flags_darwin,
    join_paths(homebrew_prefix, 'opt/zstd/lib/libzstd.a'), join_paths(native_llvm_path, 'lib/libunwind.a')
  ]
endif

airconv_lib_darwin = static_library('airconv', airconv_src,
  include_directories : [ dxmt_include_path, llvm_include_path_darwin ],
  cpp_args            : [ airconv_args ],
  dependencies        : [ dxbc_parser_native_dep ],
  link_args           : llvm_ld_flags_darwin,
  native              : dxmt_crossbuild
)

airconv_dep_darwin = declare_dependency(
  link_with           : [ airconv_lib_darwin ],
  include_directories : [ dxmt_include_path, include_directories('..') ],
  link_args           : [ llvm_ld_flags_darwin, llvm_deps ] # meh
)

# gw2 (#424): airconv_salt.h, the hash of airconv's sources and LLVM in the name of the AIR cache's
# table (src/winemetal/unix/cache.c). It runs on every build, because Meson doesn't know a file a hashed
# directory gains, and writes the header only when the hash changes. The script is outside those
# directories, so a change to it is no new salt by itself.
airconv_salt_header = custom_target('airconv_salt',
  output              : 'airconv_salt.h',
  command             : [
    import('python').find_installation(), '-I', files('../../../tools/gw2/airconv_salt.py'),
    '@OUTPUT@', meson.project_source_root(), join_paths(native_llvm_path, 'include')
  ],
  build_always_stale  : true
)

airconv_dep_darwin = declare_dependency(
  dependencies        : [ airconv_dep_darwin ],
  sources             : [ airconv_salt_header ],
  include_directories : [ include_directories('.') ]
)

airconv_cli_darwin = executable('airconv', airconv_src + airconv_cli_src,
  include_directories : [ dxmt_include_path, llvm_include_path_darwin ],
  cpp_args            : [ airconv_args ],
  dependencies        : [ dxbc_parser_native_dep ],
  link_args           : [ llvm_ld_flags_darwin, llvm_deps ],
  native              : dxmt_crossbuild
)