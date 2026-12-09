# kernel/CMakeLists.txt — NovaOS kernel (standalone CMake project)
#
# This is built as an ExternalProject from the root CMakeLists.txt,
# so it must be a standalone CMake project with its own project() call.
#
# The kernel uses a freestanding C11 compiler (x86_64-elf-gcc or clang)
# and NASM for assembly stubs.

cmake_minimum_required(VERSION 3.18)

if(NOT NOVA_BUILD_HEADER)
    set(NOVA_BUILD_HEADER "${CMAKE_CURRENT_BINARY_DIR}/nova_build_id.h")
    file(GENERATE OUTPUT "${NOVA_BUILD_HEADER}" CONTENT
        "#define NOVA_BUILD_VERSION \"manual\"\n#define NOVA_BUILD_ID \"manual\"\n")
endif()
get_filename_component(NOVA_BUILD_INCLUDE "${NOVA_BUILD_HEADER}" DIRECTORY)
project(NovaKernel C ASM_NASM)

# Locate NASM
enable_language(ASM_NASM)
find_program(NASM_BIN nasm REQUIRED)

# Source root (may be passed from parent CMake)
if(NOT DEFINED CMAKE_SOURCE_DIR)
    set(CMAKE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()

# -------------------------------------------------------------------------
# Compiler flags
# -------------------------------------------------------------------------

# Detect if we're using Clang (needs -target flag) or GCC (freestanding)
execute_process(
    COMMAND "${CMAKE_C_COMPILER}" --version
    OUTPUT_VARIABLE COMPILER_VERSION_OUTPUT
    ERROR_VARIABLE  COMPILER_VERSION_OUTPUT
)

if(COMPILER_VERSION_OUTPUT MATCHES "[Cc]lang")
    set(IS_CLANG TRUE)
    message(STATUS "Kernel compiler: clang")
else()
    set(IS_CLANG FALSE)
    message(STATUS "Kernel compiler: GCC (${CMAKE_C_COMPILER})")
endif()

set(KERNEL_CFLAGS
    -ffreestanding
    -fno-stack-protector
    -fno-builtin
    -nostdlib
    -mno-red-zone
    -fshort-wchar
    -mno-mmx
    -mno-sse
    -mno-sse2
    # Several executive globals (e.g. ObpFileType) are tentatively defined
    # in more than one translation unit and merged at link time.  Modern
    # Clang/GCC default to -fno-common, which turns that into a duplicate
    # symbol error, so request the classic common-symbol behavior here.
    -fcommon
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Werror=implicit-function-declaration
    -std=c11
    -O2
    -g
    # frame pointers: kernel faults and panics print a backtrace (ke/ksym.c)
    -fno-omit-frame-pointer
    -mno-omit-leaf-frame-pointer
)

if(IS_CLANG)
    list(APPEND KERNEL_CFLAGS
        -target x86_64-unknown-none-elf
        -mcmodel=kernel
    )
else()
    list(APPEND KERNEL_CFLAGS
        -mcmodel=kernel
    )
endif()

# NASM flags
set(CMAKE_ASM_NASM_OBJECT_FORMAT elf64)
set(CMAKE_ASM_NASM_FLAGS "-f elf64 -g -F dwarf")

# -------------------------------------------------------------------------
# Include paths (accessible to all kernel C files)
# -------------------------------------------------------------------------

set(LWIP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/lwip/src")
set(MBEDTLS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/mbedtls")
set(UACPI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/uacpi")
set(VTERM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libvterm")
set(MONOCYPHER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/monocypher")

set(KERNEL_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../include"
    "${CMAKE_CURRENT_SOURCE_DIR}/net/port"      # lwIP port: lwipopts.h, arch/cc.h
    "${LWIP_DIR}/include"
    "${MBEDTLS_DIR}/include"
    "${UACPI_DIR}/include"
    "${VTERM_DIR}/include"
    "${MONOCYPHER_DIR}"
)

# -------------------------------------------------------------------------
# Assembly sources
# -------------------------------------------------------------------------

set(KERNEL_ASM_SOURCES
    arch/x86_64/entry.asm
    arch/x86_64/isr_stubs.asm
    arch/x86_64/syscall_entry.asm
    arch/x86_64/ap_trampoline.asm
    arch/x86_64/uaccess.asm
)

# -------------------------------------------------------------------------
# C sources
# -------------------------------------------------------------------------

set(KERNEL_C_SOURCES
    arch/x86_64/gdt.c
    ke/ksym.c
    ke/prof.c
    arch/x86_64/idt.c
    arch/x86_64/apic.c
    arch/x86_64/paging.c
    arch/x86_64/xstate.c
    mm/pmm.c
    mm/vmm.c
    hal/serial.c
    hal/framebuffer.c
    hal/rtc.c
    hal/ps2.c
    hal/pci.c
    hal/fwcfg.c
    hal/acpi.c
    hal/aml.c
    hal/throttle.c
    hal/cstate.c
    hal/ec.c
    hal/gpio.c
    hal/ioapic.c
    hal/hpet.c
    hal/tco.c
    hal/wdat.c
    hal/watchdog.c
    hal/display.c
    hal/firmware.c
    hal/efi.c
    drivers/e1000.c
    drivers/virtio_net.c
    drivers/virtio_input.c
    drivers/vmbus.c
    drivers/hv_input.c
    drivers/hv_util.c
    drivers/storvsc.c
    drivers/hv_video.c
    drivers/netvsc.c
    drivers/gamepad.c
    drivers/xpad.c
    drivers/virtio_gpu.c
    drivers/ahci.c
    drivers/hda.c
    drivers/sof.c
    drivers/i2c_dw.c
    drivers/i2chid.c
    drivers/audio.c
    drivers/usb.c
    drivers/xhci.c
    drivers/ehci.c
    drivers/ohci.c
    drivers/uhci.c
    drivers/usbhid.c
    drivers/usbhub.c
    drivers/usbpnp.c
    drivers/usbmsc.c
    drivers/usbaudio.c
    drivers/nvme.c
    fs/block.c
    fs/fat.c
    fs/ntfs.c
    fs/drives.c
    fs/partition.c
    fs/persist.c
    fs/setup.c
    fs/bootfiles.c
    fs/update.c
    fs/recovery.c
    fs/reset.c
    fs/bootlog.c
    net/net.c
    net/tls.c
    net/pfx.c
    net/tls_roots.c
    net/tls_platform.c
    net/http.c
    net/sock.c
    net/wfp.c
    net/firewall.c
    um/um.c
    um/um_wm.c
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:um/um_wm_target.c>
    $<$<OR:$<BOOL:${NOVA_WM_SCENE_TEST}>,$<BOOL:${NOVA_WM_SCANOUT_DIAG}>,$<BOOL:${NOVA_WM_GL_SCANOUT_DIAG}>>:um/um_scanout_turn.c>
    um/um_console.c
    um/um_syscall.c
    um/um_thread.c
    um/um_exception.c
    um/um_gpfault.c
    um/um_socket.c
    um/um_afd.c
    um/um_wlan.c
    um/um_audio.c
    um/um_d3dkmt.c
    um/um_gpu.c
    um/um_pipe.c
    um/um_hid.c
    um/um_disk.c
    um/um_gui.c
    um/um_services.c
    um/um_driver.c
    um/um_registry.c
    um/um_accounts.c
    um/um_appx.c
    um/um_crash.c
    um/um_eventlog.c
    um/um_security.c
    ke/main.c
    ke/bootsplash.c
    ke/version.c
    ke/printf.c
    ke/scheduler.c
    ke/syscall.c
    ke/kpcr.c
    ke/smp.c
    ke/sleep.c
    ke/idle.c
    ke/timezone.c
    ke/waitq.c
    ke/probe.c
    ke/probe_test.c
    ob/ob.c
    ps/ps.c
    ps/ps_test.c
    cm/cm.c
    se/se.c
    io/io.c
    nt/alpc.c
    nt/native_ob.c
    nt/harderror.c
    nt/wnf.c
    nt/ci.c
    nt/cng.c
    nt/ci_roots.c
    nt/diagnostics.c
    nt/dma.c
    nt/dxgkrnl.c
    nt/dxgkfixture.c
    nt/dxgkprimary.c
    nt/dxgknv50.c
    nt/dxgklegacy.c
    nt/dxgkpaging.c
    nt/etw.c
    nt/exwork.c
    nt/ex.c
    nt/exports.c
    nt/hidclass.c
    nt/hidusb.c
    nt/mshidkmdf.c
    nt/kbdhid.c
    nt/intr.c
    nt/io.c
    nt/apc.c
    nt/cm.c
    nt/ke.c
    nt/ldr_resource.c
    nt/ldr.c
    nt/driver_trace.c
    nt/verifier.c
    nt/dxgkcommands.c
    nt/mm.c
    nt/ndis.c
    nt/wdi.c
    nt/wpa.c
    nt/eap.c
    nt/sae.c
    nt/ntoskrnl.c
    nt/pnp.c
    nt/po.c
    nt/ps.c
    nt/se.c
    nt/seh.c
    nt/storport.c
    nt/usbd.c
    nt/usbvideo.c
    nt/bthport.c
    nt/bthaudio.c
    nt/sbc.c
    nt/bthusb.c
    nt/hidbth.c
    nt/win10.c
    nt/win11.c
    nt/zw.c
    io/pnp.c
    mm/vma.c
    mm/section.c
    ldr/ldr.c
    ldr/user_stubs.c
    ps/csrss.c
    fs/vfs.c
    fs/initrd.c
    fs/ramfs.c
    fs/fsec.c
    gdi/gdi.c
    gdi/raster.c
    gdi/present.c
    gdi/syscursor.c
    gdi/memory.c
    gdi/png.c
    gdi/icon.c
    gdi/font_inter.c
    wm/wm.c
    wm/frame.c
    wm/geometry.c
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/geometry_txn.c>
    wm/stack_policy.c
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/show_desktop.c>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/focus_txn.c>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/position_txn.c>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/activation_txn.c>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/visibility_txn.c>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:wm/modal_txn.c>
    wm/client_surface.c
    wm/platform.c
    wm/scene.c
    wm/desktop.c
    wm/logon.c
    wm/consent.c
    wm/wallpaper.c
    wm/wallpaper_view.c
    wm/clipboard.c
    wm/input.c
    wm/kbdlayout.c
    wm/tablet.c
    apps/apps.c
    apps/ui_scroll_view.c
    apps/icon_view.c
    apps/explorer.c
    apps/explorer_view.c
    apps/settings_view.c
    apps/netsh_fw.c
    apps/settings_firewall.c
    apps/iconset.c
    apps/photos.c
    apps/photos_view.c
    apps/store.c
    apps/store_view.c
    apps/setup.c
    apps/welcome.c
    apps/welcome_view.c
    lib/string.c
)

# -------------------------------------------------------------------------
# Build
# -------------------------------------------------------------------------

# lwIP 2.2.0 (third_party/lwip, BSD licence): IPv4 and IPv6 core + Ethernet
file(GLOB LWIP_SOURCES
    "${LWIP_DIR}/core/*.c"
    "${LWIP_DIR}/core/ipv4/*.c"
    "${LWIP_DIR}/core/ipv6/*.c"
    "${LWIP_DIR}/netif/ethernet.c"
)
set_source_files_properties(${LWIP_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
list(APPEND KERNEL_C_SOURCES ${LWIP_SOURCES})

# Mbed TLS 3.6.7 (third_party/mbedtls, Apache-2.0): TLS 1.2/1.3 and X.509.
# Configured by net/port/mbedtls_nova_config.h (MBEDTLS_CONFIG_FILE, set
# for every kernel source below so all users see the same configuration).
file(GLOB MBEDTLS_SOURCES "${MBEDTLS_DIR}/library/*.c")
set_source_files_properties(${MBEDTLS_SOURCES} PROPERTIES COMPILE_OPTIONS
    "-w;-I${MBEDTLS_DIR}/library")
list(APPEND KERNEL_C_SOURCES ${MBEDTLS_SOURCES})

# uACPI (third_party/uacpi, MIT): the AML interpreter; host functions in
# hal/aml.c
file(GLOB UACPI_SOURCES "${UACPI_DIR}/source/*.c")
set_source_files_properties(${UACPI_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
list(APPEND KERNEL_C_SOURCES ${UACPI_SOURCES})

# libvterm 0.3.3 (third_party/libvterm, MIT): the Terminal's VT emulator for
# full-screen console programs; the C library it uses is apps/vterm_libc.h
file(GLOB VTERM_SOURCES "${VTERM_DIR}/src/*.c")
set_source_files_properties(${VTERM_SOURCES} PROPERTIES COMPILE_OPTIONS
    "-w;-include;${CMAKE_CURRENT_SOURCE_DIR}/apps/vterm_libc.h")
list(APPEND KERNEL_C_SOURCES ${VTERM_SOURCES})

# Monocypher 4.0.2 (third_party/monocypher, BSD-2-Clause): Ed25519, which
# checks the update channel's signature (fs/update.c)
set(MONOCYPHER_SOURCES "${MONOCYPHER_DIR}/monocypher.c" "${MONOCYPHER_DIR}/monocypher-ed25519.c")
set_source_files_properties(${MONOCYPHER_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
list(APPEND KERNEL_C_SOURCES ${MONOCYPHER_SOURCES})

# The Windows userland (userland/, tools/build_userland.py): system DLLs and
# programs built with clang for x86_64-pc-windows-msvc, embedded as data and
# installed on drive C: at boot.
file(GLOB_RECURSE USERLAND_DEPS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.rc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.ico"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.png"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*.json"
    "${CMAKE_CURRENT_SOURCE_DIR}/../userland/*/build.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/drivertest/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/kmdf/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/../tools/umdf/*"
    # build_userland.py compiles these vendored inputs through XAML/MSVC hooks;
    # they must invalidate USERLAND_C just like sources under userland/.
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.inl"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.idl"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.xaml"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.man"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.proj"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.rc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.def"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.vcxproj"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.props"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/microsoft-ui-xaml/*.targets"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wil/include/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wil/include/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wil/include/*.inl"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wil/include/*.inc"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msstl/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msstl/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msstl/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msstl/*.inl"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/msstl/inc/*"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/netsurf/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/netsurf/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/vkd3d-shader/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/vkd3d-shader/*.h")
set(USERLAND_C "${CMAKE_CURRENT_BINARY_DIR}/userland_files.c")
set(USERLAND_WM_FLAGS)
if(NOVA_WM_SURFACES_ONLY)
    list(APPEND USERLAND_WM_FLAGS --wm-surfaces-only)
endif()
add_custom_command(
    OUTPUT  "${USERLAND_C}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../tools/build_userland.py"
            ${USERLAND_WM_FLAGS} "${CMAKE_CURRENT_BINARY_DIR}/userland" "${USERLAND_C}"
            "${CMAKE_CURRENT_SOURCE_DIR}/ke/syscall.h"
    DEPENDS ${USERLAND_DEPS}
            "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/cascadia/CascadiaMono-Regular.ttf"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_hardware_diagnostics.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/hardware_diagnostics.manifest"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/themetest.manifest"
            ${VTERM_SOURCES}
            "${VTERM_DIR}/include/vterm.h"
            "${VTERM_DIR}/include/vterm_keycodes.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_calendar.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_welcome.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/welcome_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/welcome_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_store.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_update_device.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_appx_deployment.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_tcpip_config.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/store_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/store_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/store_chrome.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/store_catalog.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_novarun_console.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/ui_button.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_tray.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_dock.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_start_search.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_switcher.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_shell_switcher_geometry.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/switcher_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/switcher_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/menu_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/menu_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_context_menu.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/start_search_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/start_search_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/start_home_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/start_home_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_backdrop.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_wallpaper.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_workspace.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_desktop_icon_layout.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_desktop_workspace_layout.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_shell_dock_geometry.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/wallpaper_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/wallpaper_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wallpaper_theme.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/workspace_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/workspace_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_start_home.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_icon.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/icon_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/icon_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/dock_snapshot_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_glyph_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/dock_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/nova-wm/legacy/dock_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_shell_style.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/calendar/calendar_month.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/palette.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_surface.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_scene.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_scene_frames.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_target.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_geometry.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/geometry.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/geometry.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/geometry_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/geometry_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_focus.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_terminal.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_explorer.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_scroll.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_file_browser_points.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_file_browser_glyphs.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/explorer_chrome.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/explorer_layout.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/explorer_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/explorer_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_settings.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_stock_art.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/../userland/programs/calendar/calendar_icon.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_bluetooth_glyph.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_icon_printer_glyph.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_photos.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/photos_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/photos_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/photos_chrome.inc"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/image_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/ui_scroll_view.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/ui_scroll_view.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/focus_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/focus_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_position.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/position_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/position_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_activation.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_gui_activation.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_gui_windows.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_gui_shell.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/activation_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/activation_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_visibility.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_gui_visibility.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/visibility_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/visibility_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_modal.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/modal_txn.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/modal_txn.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_capture.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_click.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/show_desktop.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../include/nova_wm_show_desktop.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/stack_policy.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/stack_policy.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/frame.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/wm/frame.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/raster.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/raster.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/gdi.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/memory.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/font.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/gdi/font_inter.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/build_userland.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/build_netsurf.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/bundle_firefox.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/ke/syscall.h"
    COMMENT "Building the Windows userland (ntdll, kernel32, msvcrt, programs, NetSurf, Firefox)")
list(APPEND KERNEL_C_SOURCES "${USERLAND_C}")

# C object library with kernel flags
add_library(kernel_objects OBJECT ${KERNEL_C_SOURCES})
target_compile_options(kernel_objects PRIVATE ${KERNEL_CFLAGS})
target_compile_definitions(kernel_objects PRIVATE
    $<$<BOOL:${NOVA_WM_ROLE_TEST}>:NOVA_WM_ROLE_TEST>
    $<$<BOOL:${NOVA_WM_DISPLAY_TEST}>:NOVA_WM_DISPLAY_TEST>
    $<$<BOOL:${NOVA_WM_SCENE_TEST}>:NOVA_WM_SCENE_TEST>
    $<$<BOOL:${NOVA_WM_SURFACES_ONLY}>:NOVA_WM_SURFACES_ONLY>
    $<$<BOOL:${NOVA_WM_SCANOUT_DIAG}>:NOVA_WM_SCANOUT_DIAG>
    $<$<BOOL:${NOVA_WM_GL_SCANOUT_DIAG}>:NOVA_WM_GL_SCANOUT_DIAG>
    $<$<BOOL:${NOVA_WM_GL_SCENE_DIAG}>:NOVA_WM_GL_SCENE_DIAG>
    $<$<BOOL:${NOVA_WM_GL_SOFTWARE_FIRST}>:NOVA_WM_GL_SOFTWARE_FIRST>
    "MBEDTLS_CONFIG_FILE=\"mbedtls_nova_config.h\"")
target_include_directories(kernel_objects PRIVATE ${KERNEL_INCLUDE_DIRS})
set_property(SOURCE ke/main.c APPEND PROPERTY INCLUDE_DIRECTORIES "${NOVA_BUILD_INCLUDE}")

# ASM objects via NASM
set(ASM_OBJECTS "")
foreach(ASM_SRC IN LISTS KERNEL_ASM_SOURCES)
    get_filename_component(ASM_BASE ${ASM_SRC} NAME_WE)
    set(ASM_OBJ "${CMAKE_CURRENT_BINARY_DIR}/asm_${ASM_BASE}.o")
    add_custom_command(
        OUTPUT  ${ASM_OBJ}
        COMMAND nasm -f elf64 -g -F dwarf
                -I "${CMAKE_CURRENT_SOURCE_DIR}/"
                -o ${ASM_OBJ}
                "${CMAKE_CURRENT_SOURCE_DIR}/${ASM_SRC}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${ASM_SRC}"
        COMMENT "NASM: ${ASM_SRC}"
        VERBATIM
    )
    list(APPEND ASM_OBJECTS ${ASM_OBJ})
endforeach()

add_custom_target(asm_objects DEPENDS ${ASM_OBJECTS})

# -------------------------------------------------------------------------
# Link
# -------------------------------------------------------------------------

if(IS_CLANG)
    # Clang's bare ELF driver can delegate linking to the host GCC, which
    # cannot link x86-64 on an ARM host. Use the ELF linker directly.
    find_program(KERNEL_LINKER NAMES ld.lld REQUIRED)
    set(KERNEL_LINK_FLAGS -m elf_x86_64)
else()
    set(KERNEL_LINKER "${CMAKE_C_COMPILER}")
    set(KERNEL_LINK_FLAGS -nostdlib -no-pie)
endif()
list(APPEND KERNEL_LINK_FLAGS
    -T "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld"
    -static
    -z max-page-size=0x1000
)

# Archive C objects into a static library so the linker gets one argument
add_library(kernel_c_lib STATIC $<TARGET_OBJECTS:kernel_objects>)
set_target_properties(kernel_c_lib PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    OUTPUT_NAME "kernel_c"
)
add_dependencies(kernel_c_lib kernel_objects)

# Final link step — use the archive + ASM objects.  Twice: the first link
# (no symbol table) gives tools/mkksyms.py the functions' addresses, the
# second embeds them (.ksyms, after .text, so nothing in .text moves; the
# --check proves it)
set(KSYMS_S "${CMAKE_CURRENT_BINARY_DIR}/ksyms.S")
set(KSYMS_O "${CMAKE_CURRENT_BINARY_DIR}/ksyms.o")
add_custom_command(
    OUTPUT  "${CMAKE_CURRENT_BINARY_DIR}/kernel.elf"
    COMMAND "${KERNEL_LINKER}"
            ${KERNEL_LINK_FLAGS}
            -o "${CMAKE_CURRENT_BINARY_DIR}/kernel_nosyms.elf"
            ${ASM_OBJECTS}
            "${CMAKE_CURRENT_BINARY_DIR}/libkernel_c.a"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../tools/mkksyms.py"
            "${CMAKE_CURRENT_BINARY_DIR}/kernel_nosyms.elf" "${KSYMS_S}"
    COMMAND ${CMAKE_C_COMPILER} $<$<BOOL:${IS_CLANG}>:-target> $<$<BOOL:${IS_CLANG}>:x86_64-unknown-none-elf>
            -c "${KSYMS_S}" -o "${KSYMS_O}"
    COMMAND "${KERNEL_LINKER}"
            ${KERNEL_LINK_FLAGS}
            -o "${CMAKE_CURRENT_BINARY_DIR}/kernel.elf"
            ${ASM_OBJECTS}
            "${CMAKE_CURRENT_BINARY_DIR}/libkernel_c.a"
            "${KSYMS_O}"
    COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/../tools/mkksyms.py" --check
            "${CMAKE_CURRENT_BINARY_DIR}/kernel.elf" "${KSYMS_S}"
    DEPENDS
            ${ASM_OBJECTS}
            kernel_c_lib
            "${KERNEL_LINKER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld"
            "${CMAKE_CURRENT_SOURCE_DIR}/../tools/mkksyms.py"
    COMMENT "Linking kernel.elf (twice: the second with its symbol table)"
    VERBATIM
)

add_custom_target(kernel_elf ALL
    DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/kernel.elf"
)
add_dependencies(kernel_elf asm_objects kernel_c_lib)

# Copy to binary dir root (parent CMake looks here)
add_custom_command(
    TARGET  kernel_elf POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy
            "${CMAKE_CURRENT_BINARY_DIR}/kernel.elf"
            "${CMAKE_BINARY_DIR}/kernel.elf"
)
