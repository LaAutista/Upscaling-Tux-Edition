set_xmakever("3.0.0")

-- Cross build on a Linux host (clang-cl + lld-link against an xwin sysroot, see LINUX.md). On Windows
-- nothing below changes: every Linux-only line sits behind this switch.
local linux_host = is_host("linux")
if linux_host then
    -- Keep the builder's folders out of the DLL and the PDB. The most general rule comes first: clang
    -- lets a later (and a longer) prefix win.
    local maps = {
        { os.getenv("HOME"), "/builder" },
        { os.getenv("XMAKE_GLOBALDIR"), "/xmake" },
        { get_config("sdk"), "/winsysroot" },
        { path.directory(os.projectdir()), "/src" },
    }
    for _, map in ipairs(maps) do
        if map[1] and #map[1] > 1 then
            add_cxflags("clang_cl::/clang:-ffile-prefix-map=" .. map[1] .. "=" .. map[2], { force = true })
        end
    end
    add_ldflags("/pdbsourcepath:/src", { force = true })
    add_shflags("/pdbsourcepath:/src", "/pdbaltpath:%_PDB%", { force = true })
end

-- include subprojects
includes("lib/commonlibf4")

-- set project constants
set_project("Upscaling")
set_version("1.8.1")
set_license("GPL-3.0")
set_languages("c++23")
set_warnings("allextra")
set_arch("x64")

-- add common rules
add_rules("mode.debug", "mode.releasedbg")
if not linux_host then
    add_rules("plugin.vsxmake.autoupdate")
end

add_defines("COMMONLIB_RUNTIMECOUNT=3")

if linux_host then
    -- The three header-only packages are taken from extern/vendor instead (their package builds do not pass
    -- under a clang-cl cross build); LINUX.md lists the versions.
    add_requires("simpleini")
else
    add_requires("directxtk", "directx-headers", "magic_enum", "simpleini")
end

-- define targets
option("nr_capture")
    set_default(false)
    set_showmenu(true)
    set_description("Enable NR diagnostic capture and its developer menu controls")
option_end()

target("Upscaling")
    set_kind("shared")
    set_filename("Upscaling.dll")
    set_extension(".dll")
    add_deps("commonlibf4")
    if linux_host then
        add_packages("simpleini")
        add_includedirs("extern/vendor/magic_enum/include", "extern/vendor/DirectX-Headers/include", "extern/vendor/DirectXTK/Inc")
    else
        add_packages("directxtk", "directx-headers", "magic_enum", "simpleini")
    end

    on_load(function (target)
        import("core.base.semver")
        local version = semver.new(target:version())
        target:add("defines",
            "UPSCALING_VERSION_MAJOR=" .. version:major(),
            "UPSCALING_VERSION_MINOR=" .. version:minor(),
            "UPSCALING_VERSION_PATCH=" .. version:patch())
    end)

    -- add src files
    add_files("src/**.cpp")
    if has_config("nr_capture") then
        add_defines("UPSCALING_NR_CAPTURE")
    else
        remove_files("src/NRDiagnosticCapture.cpp")
    end
    add_headerfiles("src/**.h")
    add_headerfiles("include/**.h", "include/**.hpp")
    add_includedirs("src", "include")
    add_includedirs("extern/XeSS/inc")
    add_includedirs("extern/Streamline/include")
    add_includedirs("extern/Streamline/external/ngx-sdk/include")
    add_includedirs("extern/FidelityFX-SDK/Kits/FidelityFX/api/include")
    add_includedirs("extern/FidelityFX-SDK/Kits/FidelityFX/backend/dx12")
    add_includedirs("extern/FidelityFX-SDK/Kits/FidelityFX/upscalers/include")
    add_includedirs("extern/FidelityFX-SDK/Kits/FidelityFX/framegeneration/include")
    add_includedirs("extern/FidelityFX-SDK/Kits/FidelityFX/framegeneration/include/dx12")
    set_pcxxheader("include/PCH.h")

    add_links("d3d11", "d3d12", "d3dcompiler", "gdi32", "bcrypt", "version")
    add_links("runtimeobject", "oleaut32")

    add_linkdirs("include/detours/Release", { public = false })
    add_links("detours")

    add_linkdirs("extern/FidelityFX-SDK/Kits/FidelityFX/signedbin", { public = false })
    add_links("amd_fidelityfx_loader_dx12")
    add_links("delayimp")
    add_shflags("/DELAYLOAD:amd_fidelityfx_loader_dx12.dll", { force = true })

    add_defines("_AMD64_", "_WINDOWS", "_UNICODE")
    add_cxxflags("cl::/bigobj", "cl::/MP", "cl::/permissive-", "cl::/Zc:__cplusplus", "cl::/arch:AVX")
    add_cxxflags("clang_cl::/bigobj", "clang_cl::/arch:AVX")

    after_build(function (target)
        local signedbin = path.join(os.projectdir(), "extern", "FidelityFX-SDK", "Kits", "FidelityFX", "signedbin")
        os.cp(path.join(signedbin, "amd_fidelityfx_loader_dx12.dll"), target:targetdir())
        os.cp(path.join(signedbin, "amd_fidelityfx_upscaler_dx12.dll"), target:targetdir())
        os.cp(path.join(signedbin, "amd_fidelityfx_framegeneration_dx12.dll"), target:targetdir())
        local xess = path.join(os.projectdir(), "extern", "XeSS")
        for _, dll in ipairs({"libxess.dll", "libxess_fg.dll", "libxell.dll"}) do
            os.cp(path.join(xess, "bin", dll), target:targetdir())
        end
        os.cp(path.join(xess, "LICENSE.txt"), path.join(target:targetdir(), "XeSS-LICENSE.txt"))
    end)
