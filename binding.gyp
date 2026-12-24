{
  "targets": [
    {
      "target_name": "windows_process_tree",
      "dependencies": [
        "<!(node -p \"require('node-addon-api').targets\"):node_addon_api_except",
      ],
      "conditions": [
        ['OS=="win"', {
          "sources": [
            "src/acl.cc",
            "src/addon.cc",
            "src/cpu_worker.cc",
            "src/process.cc",
            "src/process_worker.cc",
            "src/process_commandline.cc"
          ],
          "defines": [
            "NAPI_VERSION=9",
            # A queued ACL completion cannot settle its promise in a terminating worker.
            "NODE_API_SWALLOW_UNTHROWABLE_EXCEPTIONS",
            "WIN32_LEAN_AND_MEAN",
            "NOMINMAX"
          ],
          "include_dirs": [],
          "libraries": [ 'psapi.lib', 'advapi32.lib' ],
          "msvs_configuration_attributes": {
            "SpectreMitigation": "Spectre"
          },
          "msvs_settings": {
            "VCCLCompilerTool": {
              "AdditionalOptions": [
                "/std:c++20",
                "/Zc:__cplusplus",
                "/guard:cf",
                "/sdl",
                "/W3",
                "/we4146",
                "/we4244",
                "/we4267",
                "/ZH:SHA_256"
              ]
            },
            "VCLinkerTool": {
              "AdditionalOptions": [
                "/DYNAMICBASE",
                "/guard:cf"
              ]
            }
          }
        }]
      ]
    }
  ]
}
