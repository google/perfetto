# Copyright (C) 2021 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Recipe for building Perfetto."""

import re

from recipe_engine.post_process import DoesNotRun, DropExpectation, StatusFailure
from recipe_engine.recipe_api import Property

DEPS = [
    'depot_tools/gsutil',
    'recipe_engine/archive',
    'recipe_engine/buildbucket',
    'recipe_engine/cipd',
    'recipe_engine/context',
    'recipe_engine/file',
    'recipe_engine/path',
    'recipe_engine/platform',
    'recipe_engine/properties',
    'recipe_engine/raw_io',
    'recipe_engine/step',
    'macos_sdk',
    'windows_sdk',
]

OFFICIAL_REPOSITORY = (
    'https://chromium.googlesource.com/external/github.com/google/perfetto')
ALLOWED_REF_RE = re.compile(
    r'refs/(?:heads/upstream/main|tags/upstream/v[0-9A-Za-z._-]+)')

PROPERTIES = {
    'repository': Property(kind=str, default=OFFICIAL_REPOSITORY),
}

ARTIFACTS = [
    {
        'name': 'trace_processor_shell'
    },
    {
        'name': 'traceconv',
    },
    {
        'name': 'tracebox',
        'exclude_platforms': ['windows-amd64']
    },
    {
        'name': 'perfetto'
    },
    {
        'name': 'traced'
    },
    {
        'name': 'traced_probes',
        'exclude_platforms': ['windows-amd64']
    },
    {
        # GN shared_library target name; the output file is
        # libheapprofd_glibc_preload.so (GN adds lib prefix + .so suffix).
        'name': 'heapprofd_glibc_preload',
        'file': 'libheapprofd_glibc_preload.so',
        'include_platforms': ['linux-amd64', 'linux-arm', 'linux-arm64'],
    },
]


class BuildContext:

  def __init__(self, src_dir):
    self.src_dir = src_dir
    self.git_revision = None
    self.maybe_git_tag = None


def GnArgs(ctx, platform):
  (os, cpu) = platform.split('-')
  base_args = " ".join([
      'is_clang=true', 'monolithic_binaries=true', 'is_debug=false',
      'enable_perfetto_etm_importer=false'
  ])
  if os not in ('android', 'linux', 'mac'):
    return base_args  # No cross-compiling on Windows.
  cpu = 'x64' if cpu == 'amd64' else cpu  # GN calls it "x64".
  args = base_args + ' target_os="{}" target_cpu="{}"'.format(os, cpu)
  if platform == 'linux-amd64':
    # linux-amd64 is not cross-compiled so GN doesn't pick a sysroot by
    # default. Build against the Debian sysroot (the same release used for
    # linux-arm{,64}) so that the glibc baseline of the released binaries
    # doesn't depend on the OS of the bot.
    sysroot = ctx.src_dir.join('buildtools', 'debian_bullseye_amd64-sysroot')
    args += ' sysroot="{}"'.format(sysroot)
  return args


def should_build_artifact(artifact, platform):
  if platform in artifact.get('exclude_platforms', []):
    return False
  include_platforms = artifact.get('include_platforms', None)
  if include_platforms is not None and platform not in include_platforms:
    return False
  return True


def UploadArtifact(api, ctx, platform, out_dir, artifact):
  if not should_build_artifact(artifact, platform):
    return

  # We want to use the stripped binaries except on Windows where we don't generate
  # them.
  exe_dir = out_dir if api.platform.is_win else out_dir.join('stripped')

  # Compute the exact artifact path. Use 'file' override when present (e.g.
  # for shared libraries whose output name differs from the GN target name).
  gcs_upload_dir = ctx.maybe_git_tag if ctx.maybe_git_tag else ctx.git_revision
  if 'file' in artifact:
    artifact_ext = artifact['file']
  else:
    artifact_ext = artifact['name'] + ('.exe' if api.platform.is_win else '')
  source_path = exe_dir.join(artifact_ext)

  # Upload to GCS bucket - build all target paths first
  gcs_paths = ['{}/{}/{}'.format(gcs_upload_dir, platform, artifact_ext)]
  gcs_paths.append('latest/{}/{}'.format(platform, artifact_ext))
  if ctx.maybe_git_tag:
    gcs_paths.append('latest-tagged/{}/{}'.format(platform, artifact_ext))

  # Upload binary to all target paths
  for gcs_path in gcs_paths:
    api.gsutil.upload(source_path, 'perfetto-luci-artifacts', gcs_path)

  # Upload .pdb files (Windows only) to all target paths
  if api.platform.is_win:
    pdb_path = exe_dir.join(artifact_ext + '.pdb')
    for gcs_path in gcs_paths:
      api.gsutil.upload(pdb_path, 'perfetto-luci-artifacts', gcs_path + '.pdb')

  # Create the CIPD package definition from the artifact path.
  cipd_pkg_name = 'perfetto/{}/{}'.format(artifact['name'], platform)
  pkg_def = api.cipd.PackageDefinition(
      package_name=cipd_pkg_name, package_root=exe_dir)
  pkg_def.add_file(source_path)

  # Actually build the CIPD pakcage
  cipd_pkg_file_name = '{}-{}.cipd'.format(artifact['name'], platform)
  cipd_pkg_file = api.path['cleanup'].join(cipd_pkg_file_name)
  api.cipd.build_from_pkg(
      pkg_def=pkg_def,
      output_package=cipd_pkg_file,
  )

  # If we have a git tag, add that to the CIPD tags.
  tags = {
      'git_revision': ctx.git_revision,
  }
  if ctx.maybe_git_tag:
    tags['git_tag'] = ctx.maybe_git_tag

  # Upload the package and register with refs
  refs = ['latest']
  if ctx.maybe_git_tag:
    refs.append('latest-tagged')

  api.cipd.register(
      package_name=cipd_pkg_name,
      package_path=cipd_pkg_file,
      refs=refs,
      tags=tags,
  )


def UploadSDK(api, ctx):
  sdk_staging = api.path['cleanup'].join('sdk')
  api.file.ensure_directory('ensure sdk staging', sdk_staging)

  # We use --sdk all to generate both C and C++ SDKs.
  # It will create perfetto.h, perfetto.cc, perfetto_c.h, perfetto_c.cc
  # in the output directory.
  api.step('generate sdk', [
      'python3',
      ctx.src_dir.join('tools', 'gen_amalgamated'), '--sdk', 'all', '--output',
      sdk_staging.join('perfetto')
  ])

  # Ship the LICENSE alongside the SDK sources in each zip.
  api.file.copy('copy LICENSE', ctx.src_dir.join('LICENSE'),
                sdk_staging.join('LICENSE'))

  gcs_upload_dir = ctx.maybe_git_tag if ctx.maybe_git_tag else ctx.git_revision
  gcs_base_path = '{}/sdk'.format(gcs_upload_dir)

  def zip_and_upload(name, files, gcs_name):
    zip_path = api.path['cleanup'].join(gcs_name)
    pkg = api.archive.package(sdk_staging)
    for f in files:
      pkg = pkg.with_file(sdk_staging.join(f))
    pkg.archive('zip ' + name, zip_path)

    # Upload to revision dir
    api.gsutil.upload(zip_path, 'perfetto-luci-artifacts',
                      '{}/{}'.format(gcs_base_path, gcs_name))

    # Upload to latest
    api.gsutil.upload(zip_path, 'perfetto-luci-artifacts',
                      'latest/sdk/{}'.format(gcs_name))

    if ctx.maybe_git_tag:
      api.gsutil.upload(zip_path, 'perfetto-luci-artifacts',
                        'latest-tagged/sdk/{}'.format(gcs_name))

  zip_and_upload('cpp sdk', ['perfetto.h', 'perfetto.cc', 'LICENSE'],
                 'perfetto-cpp-sdk-src.zip')
  zip_and_upload('c sdk', ['perfetto_c.h', 'perfetto_c.cc', 'LICENSE'],
                 'perfetto-c-sdk-src.zip')


def BuildForPlatform(api, ctx, platform):
  out_dir = ctx.src_dir.join('out', platform)

  # Build Perfetto.
  # There should be no need for internet access here.

  with api.context(cwd=ctx.src_dir), api.macos_sdk(), api.windows_sdk():
    targets = [
        x['name'] for x in ARTIFACTS if should_build_artifact(x, platform)
    ]
    args = GnArgs(ctx, platform)
    api.step('gn gen',
             ['python3', 'tools/gn', 'gen', out_dir, '--args={}'.format(args)])
    api.step('gn clean', ['python3', 'tools/gn', 'clean', out_dir])
    api.step('ninja', ['python3', 'tools/ninja', '-C', out_dir] + targets)

  # Upload stripped artifacts using gsutil if we're on the official builder.
  if 'official' not in api.buildbucket.builder_name:
    return

  with api.step.nest('Artifact upload'), api.context(cwd=ctx.src_dir):
    for artifact in ARTIFACTS:
      UploadArtifact(api, ctx, platform, out_dir, artifact)


def RunSteps(api, repository):
  if repository != OFFICIAL_REPOSITORY:
    api.step.empty(
        'invalid repository',
        status=api.step.FAILURE,
        step_text='Expected %r, got %r' % (OFFICIAL_REPOSITORY, repository),
    )

  build_input = api.buildbucket.build.input
  ref = (
      build_input.gitiles_commit.ref
      if build_input.gitiles_commit.ref else 'refs/heads/upstream/main')
  if not ALLOWED_REF_RE.fullmatch(ref) or '..' in ref:
    api.step.empty(
        'invalid ref',
        status=api.step.FAILURE,
        step_text='Disallowed gitiles_commit.ref: %r' % (ref,),
    )

  src_dir = api.path['cache'].join('builder', 'perfetto')

  # Crate the context we use in all the building stages.
  ctx = BuildContext(src_dir)

  # Fetch the Perfetto repo.
  with api.step.nest('git'), api.context(infra_steps=True):
    api.file.ensure_directory('ensure source dir', src_dir)
    api.step('init', ['git', 'init', src_dir])
    with api.context(cwd=src_dir):
      # Fetch tags so `git describe` works.
      api.step('fetch',
               ['git', 'fetch', '--tags', '--force', '--', repository, ref])
      api.step('checkout', ['git', 'checkout', 'FETCH_HEAD'])

      # Store information about the git revision and the tag if available.
      ctx.git_revision = api.step(
          'rev-parse', ['git', 'rev-parse', 'HEAD'],
          stdout=api.raw_io.output_text()).stdout.strip()
      ctx.maybe_git_tag = ref.replace(
          'refs/tags/upstream/',
          '') if ref.startswith('refs/tags/upstream/') else None

  # Pull all deps here.
  with api.context(cwd=src_dir, infra_steps=True):
    extra_args = []
    if 'android' in api.buildbucket.builder_name:
      extra_args += ['--android']
    elif api.platform.is_linux:
      # Pull the Debian sysroots for linux-x64 and linux-arm{,64}.
      extra_args += ['--linux-arm', '--linux-x64']
    elif api.platform.is_win:
      extra_args += ['--no-dev-tools']
    api.step('build-deps', ['python3', 'tools/install-build-deps'] + extra_args)

  if api.platform.is_win:
    BuildForPlatform(api, ctx, 'windows-amd64')
  elif api.platform.is_mac:
    with api.step.nest('mac-amd64'):
      BuildForPlatform(api, ctx, 'mac-amd64')
    with api.step.nest('mac-arm64'):
      BuildForPlatform(api, ctx, 'mac-arm64')
  elif 'android' in api.buildbucket.builder_name:
    with api.step.nest('android-arm'):
      BuildForPlatform(api, ctx, 'android-arm')
    with api.step.nest('android-arm64'):
      BuildForPlatform(api, ctx, 'android-arm64')
    with api.step.nest('android-x86'):
      BuildForPlatform(api, ctx, 'android-x86')
    with api.step.nest('android-x64'):
      BuildForPlatform(api, ctx, 'android-x64')
  elif api.platform.is_linux:
    with api.step.nest('linux-amd64'):
      BuildForPlatform(api, ctx, 'linux-amd64')
    with api.step.nest('linux-arm'):
      BuildForPlatform(api, ctx, 'linux-arm')
    with api.step.nest('linux-arm64'):
      BuildForPlatform(api, ctx, 'linux-arm64')

    if 'official' in api.buildbucket.builder_name:
      with api.step.nest('SDK upload'):
        UploadSDK(api, ctx)


def GenTests(api):
  for target in ('android', 'linux', 'mac', 'win'):
    host = 'linux' if target == 'android' else target
    yield (api.test('ci_' + target) + api.platform.name(host) +
           api.buildbucket.ci_build(
               project='perfetto',
               builder='perfetto-official-builder-%s' % target,
               git_repo='github.com/google/perfetto',
               git_ref='refs/heads/upstream/main',
           ))

  yield (api.test('ci_tag') + api.platform.name('linux') +
         api.buildbucket.ci_build(
             project='perfetto',
             builder='official',
             git_repo='github.com/google/perfetto',
             git_ref='refs/tags/upstream/v50.1'))

  yield (api.test('unofficial') + api.platform.name('linux') +
         api.buildbucket.ci_build(
             project='perfetto',
             git_repo='github.com/google/perfetto',
             git_ref='refs/heads/upstream/main'))

  yield (api.test('invalid_repository', status='FAILURE') +
         api.platform.name('linux') + api.buildbucket.ci_build(
             project='perfetto',
             builder='perfetto-official-builder-linux',
             git_repo='github.com/google/perfetto',
             git_ref='refs/heads/upstream/main',
         ) + api.properties(repository='https://evil.example/perfetto.git') +
         api.post_process(StatusFailure) +
         api.post_process(DoesNotRun, 'git.fetch') +
         api.post_process(DropExpectation))

  yield (api.test('invalid_repository_flag', status='FAILURE') +
         api.platform.name('linux') + api.buildbucket.ci_build(
             project='perfetto',
             builder='perfetto-official-builder-linux',
             git_repo='github.com/google/perfetto',
             git_ref='refs/heads/upstream/main',
         ) + api.properties(repository='--upload-pack=evil') +
         api.post_process(StatusFailure) +
         api.post_process(DoesNotRun, 'git.fetch') +
         api.post_process(DropExpectation))

  yield (api.test('invalid_ref', status='FAILURE') +
         api.platform.name('linux') + api.buildbucket.ci_build(
             project='perfetto',
             builder='perfetto-official-builder-linux',
             git_repo='github.com/google/perfetto',
             git_ref='refs/heads/upstream/dev/attacker',
         ) + api.post_process(StatusFailure) +
         api.post_process(DoesNotRun, 'git.fetch') +
         api.post_process(DropExpectation))

  yield (api.test('invalid_ref_traversal', status='FAILURE') +
         api.platform.name('linux') + api.buildbucket.ci_build(
             project='perfetto',
             builder='perfetto-official-builder-linux',
             git_repo='github.com/google/perfetto',
             git_ref='refs/tags/upstream/v1..2',
         ) + api.post_process(StatusFailure) +
         api.post_process(DoesNotRun, 'git.fetch') +
         api.post_process(DropExpectation))
