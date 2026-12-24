Pod::Spec.new do |spec|
  spec.name             = 'MdeDynamicEngine'
  spec.version          = '0.1.0'
  spec.summary          = 'Legacy Dynamic Engine (mde) iOS facade: catalog-driven dynamic ability engine behind a stateless C99 ABI.'
  spec.description      = <<-DESC
  Ships the prebuilt MdeDynamicEngine.xcframework (arm64 device + arm64 simulator) produced by
  packaging/build-ios-xcframework.sh. The host app owns its JavaScript runtime and injects it
  through the host bridge; the binary itself carries no JS engine symbols.
                       DESC
  spec.homepage         = 'https://example.invalid/compat'
  spec.license          = { :type => 'Apache-2.0', :text => <<-'LICENSE' }
  Licensed under the Apache License, Version 2.0.
                       LICENSE
  spec.author           = { 'mde' => 'mde@example.invalid' }
  spec.source           = { :path => '.' }
  spec.vendored_frameworks = 'MdeDynamicEngine.xcframework'
  spec.platform         = :ios, '15.0'
  spec.swift_versions   = ['5.0']
  spec.libraries        = 'c++'
  spec.pod_target_xcconfig = {
    'HEADER_SEARCH_PATHS' => '"${PODS_ROOT}/Headers/Private/MdeDynamicEngine"',
    'CLANG_ENABLE_MODULES' => 'YES'
  }
  spec.user_target_xcconfig = { 'OTHER_LDFLAGS' => '-lc++' }
end
