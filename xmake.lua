add_rules("mode.debug", "mode.release")
add_rules("plugin.compile_commands.autoupdate", {outputdir = "."})

set_languages("cxx23")
set_toolchains("clang-cl")

-- System-free / low-dependency UI foundation shared by every binary in the
-- Underway family. UnderwayShell compiles its own copies through the glob in
-- its target; this list feeds the satellite binaries (UnderwayFiles) so the
-- decoupling itself is compile-verified on every build. app_launcher and
-- popup_menu are shell32/ole32-level only — never the WASAPI/WMI chain.
local shared_ui_modules = {
    "src/shell/layout.ixx",
    "src/shell/color.ixx",
    "src/shell/anim.ixx",
    "src/shell/shadow.ixx",
    "src/shell/svg_wallpaper.ixx",
    "src/shell/d2d_context.ixx",
    "src/shell/ui_core.ixx",
    "src/shell/ime.ixx",
    "src/shell/popup_menu.ixx",
    "src/shell/shell_log.ixx",
    "src/shell/file_search.ixx",
    "src/shell/app_launcher.ixx",
}

target("Underway")
    set_kind("binary")
    set_policy("windows.manifest.uac", "invoker")
    add_files("src/launcher/*.cpp")
    add_files("assets/underway.rc")
    add_defines("UNICODE","_UNICODE","NOMINMAX","_CRT_SECURE_NO_WARNINGS","WIN32_LEAN_AND_MEAN")
    add_syslinks("user32", "advapi32", "shell32")

target("UnderwayShell")
    set_kind("binary")
    add_files("src/shell/*.cpp")
    add_files("src/shell/*.ixx")
    add_files("assets/underway.rc")
    add_files("assets/shell_wallpapers.rc")
    add_defines("UNICODE","_UNICODE","NOMINMAX","_CRT_SECURE_NO_WARNINGS","WIN32_LEAN_AND_MEAN")
    add_ldflags("/subsystem:windows", {force = true})
    add_syslinks("user32", "imm32", "d2d1", "d3d11", "dxgi", "dcomp", "dwmapi", "dwrite", "windowscodecs", "ole32", "shell32", "gdi32", "uuid", "advapi32", "shlwapi", "iphlpapi", "oleaut32", "wbemuuid")

-- Pure-logic unit tests: color/layout/anim/shadow math only, no window or GPU.
-- The shell modules are compiled into this target directly (each xmake target
-- owns its module object files), so the shell binary stays untouched.
-- Underway Files — native GNOME 48 CSD file manager (M0 chrome skeleton).
-- Crashes are isolated from the shell process by design; it reuses only the
-- system-free rendering foundation, never the shell's window management.
target("UnderwayFiles")
    set_kind("binary")
    add_files("src/files/*.cpp", "src/files/*.ixx")
    add_files(shared_ui_modules)
    add_files("assets/underway.rc")
    add_includedirs("src")
    add_defines("UNICODE","_UNICODE","NOMINMAX","_CRT_SECURE_NO_WARNINGS","WIN32_LEAN_AND_MEAN")
    add_ldflags("/subsystem:windows", {force = true})
    add_syslinks("user32", "imm32", "d2d1", "d3d11", "dxgi", "dcomp", "dwmapi", "dwrite", "windowscodecs", "ole32", "shell32", "gdi32", "uuid", "advapi32", "shlwapi", "netapi32", "bcrypt")

target("UnderwayTests")
    set_kind("binary")
    set_default(false)
    add_files("tests/*.cpp")
    add_files("src/shell/layout.ixx")
    add_files("src/shell/color.ixx")
    add_files("src/shell/anim.ixx")
    add_files("src/shell/shadow.ixx")
    add_files("src/shell/dash_model.ixx")
    add_files("src/shell/app_catalog.ixx")
    add_files("src/shell/app_launcher.ixx")
    add_files("src/shell/file_search.ixx")
    add_files("src/shell/shell_log.ixx")
    add_files("src/shell/ui_core.ixx")
    add_files("src/shell/popup_menu.ixx")
    add_files("src/files/files_layout.ixx")
    add_files("src/files/files_model.ixx")
    add_files("src/files/files_thumbs.ixx")
    add_files("src/files/files_transfer_model.ixx")
    add_files("src/files/files_search.ixx")
    add_files("src/files/files_preview.ixx")
    add_files("src/files/files_props_model.ixx")
    add_files("src/files/files_props_ui.ixx")
    add_files("src/files/files_size_scan.ixx")
    add_files("src/files/files_acl.ixx")
    add_defines("UNICODE","_UNICODE","NOMINMAX","_CRT_SECURE_NO_WARNINGS","WIN32_LEAN_AND_MEAN")
    add_files("src/shell/system_status.ixx")
    add_files("src/shell/window_mgr.ixx")
    add_files("src/shell/alt_tab.ixx")
    add_files("src/shell/tray_wire.ixx")
    add_files("src/shell/ime_model.ixx")
    add_files("src/shell/ime_osd.ixx")
    -- alt_tab pulls the full render chain: widgets/d2d/svg and the desktop
    -- controller (home of WindowMruTracker) must compile into the test
    -- binary as well, since xmake owns module objects per target.
    add_files("src/shell/widgets.ixx")
    add_files("src/shell/d2d_context.ixx")
    add_files("src/shell/svg_wallpaper.ixx")
    add_files("src/shell/desktop_shell.ixx")
    add_includedirs("src")
    add_syslinks("user32", "imm32", "d2d1", "d3d11", "dxgi", "dcomp", "dwmapi", "dwrite", "windowscodecs", "ole32", "shell32", "gdi32", "uuid", "advapi32", "shlwapi", "iphlpapi", "oleaut32", "wbemuuid", "netapi32", "bcrypt")

task("bundle-weasel")
    set_category("plugin")
    on_run(function ()
        os.execv("pwsh", {"-NoProfile", "-File", "scripts/bundle-weasel.ps1"})
    end)
    set_menu {usage = "xmake bundle-weasel", description = "Download and pre-deploy Weasel into vendor/weasel."}
--
-- If you want to known more usage about xmake, please see https://xmake.io
--
-- ## FAQ
--
-- You can enter the project directory firstly before building project.
--
--   $ cd projectdir
--
-- 1. How to build project?
--
--   $ xmake
--
-- 2. How to configure project?
--
--   $ xmake f -p [macosx|linux|iphoneos ..] -a [x86_64|i386|arm64 ..] -m [debug|release]
--
-- 3. Where is the build output directory?
--
--   The default output directory is `./build` and you can configure the output directory.
--
--   $ xmake f -o outputdir
--   $ xmake
--
-- 4. How to run and debug target after building project?
--
--   $ xmake run [targetname]
--   $ xmake run -d [targetname]
--
-- 5. How to install target to the system directory or other output directory?
--
--   $ xmake install
--   $ xmake install -o installdir
--
-- 6. Add some frequently-used compilation flags in xmake.lua
--
-- @code
--    -- add debug and release modes
--    add_rules("mode.debug", "mode.release")
--
--    -- add macro definition
--    add_defines("NDEBUG", "_GNU_SOURCE=1")
--
--    -- set warning all as error
--    set_warnings("all", "error")
--
--    -- set language: c99, c++11
--    set_languages("c99", "c++11")
--
--    -- set optimization: none, faster, fastest, smallest
--    set_optimize("fastest")
--
--    -- add include search directories
--    add_includedirs("/usr/include", "/usr/local/include")
--
--    -- add link libraries and search directories
--    add_links("tbox")
--    add_linkdirs("/usr/local/lib", "/usr/lib")
--
--    -- add system link libraries
--    add_syslinks("z", "pthread")
--
--    -- add compilation and link flags
--    add_cxflags("-stdnolib", "-fno-strict-aliasing")
--    add_ldflags("-L/usr/local/lib", "-lpthread", {force = true})
--
-- @endcode
--

