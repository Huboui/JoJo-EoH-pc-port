// SPDX-License-Identifier: GPL-2.0-or-later

use std::ffi::CStr;
use std::os::raw::{c_char, c_void};
use std::ptr;

#[cfg(target_os = "windows")]
use windows_sys::Win32::Foundation::FreeLibrary;
#[cfg(target_os = "windows")]
use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress, LoadLibraryW};

#[cfg(target_os = "windows")]
const IMAGE_FILE_MACHINE_ARM64: u16 = 0xAA64;
const QUALCOMM_VENDOR_ID: u32 = 0x5143;

#[cfg(target_os = "windows")]
extern "system" {
    fn GetCurrentProcess() -> *mut c_void;
}

#[cfg(not(target_os = "windows"))]
extern "C" {
    fn dlopen(filename: *const c_char, flags: i32) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
    fn dlclose(handle: *mut c_void) -> i32;
}

#[derive(Debug, Clone)]
pub struct HardwareProfile {
    pub is_arm64_host: bool,
    pub is_adreno_gpu: bool,
    pub gpu_name: String,
    pub gpu_vendor_id: u32,
}

impl HardwareProfile {
    pub fn is_arm_or_adreno(&self) -> bool {
        self.is_arm64_host || self.is_adreno_gpu
    }
}

pub fn detect_hardware() -> HardwareProfile {
    let is_arm64_host = detect_arm64_host();
    let (is_adreno_gpu, gpu_name, gpu_vendor_id) = detect_vulkan_gpu();
    HardwareProfile {
        is_arm64_host,
        is_adreno_gpu,
        gpu_name,
        gpu_vendor_id,
    }
}

#[cfg(target_os = "windows")]
fn detect_arm64_host() -> bool {
    unsafe {
        let name: Vec<u16> = "kernel32.dll\0".encode_utf16().collect();
        let hmod = GetModuleHandleW(name.as_ptr());
        if hmod.is_null() {
            return false;
        }
        let sym = GetProcAddress(hmod, b"IsWow64Process2\0".as_ptr());
        let Some(f) = sym else {
            return false;
        };
        type IsWow64Process2Fn =
            unsafe extern "system" fn(*mut c_void, *mut u16, *mut u16) -> i32;
        let is_wow64_process2: IsWow64Process2Fn = std::mem::transmute(f);
        let mut process_machine: u16 = 0;
        let mut native_machine: u16 = 0;
        if is_wow64_process2(GetCurrentProcess(), &mut process_machine, &mut native_machine) == 0 {
            return false;
        }
        native_machine == IMAGE_FILE_MACHINE_ARM64
    }
}

#[cfg(not(target_os = "windows"))]
fn detect_arm64_host() -> bool {
    if cfg!(target_arch = "aarch64") {
        return true;
    }
    if let Ok(out) = std::process::Command::new("uname").arg("-m").output() {
        if out.status.success() {
            let arch = String::from_utf8_lossy(&out.stdout).trim().to_ascii_lowercase();
            if arch.contains("aarch64") || arch.contains("arm64") {
                return true;
            }
        }
    }
    if let Ok(cpuinfo) = std::fs::read_to_string("/proc/cpuinfo") {
        let lower = cpuinfo.to_ascii_lowercase();
        if lower.contains("aarch64") || lower.contains("cpu architecture: 8") {
            return true;
        }
    }
    false
}

// Minimal Vulkan 1.0 ABI structs for zero-dependency vendor/device probing.
#[repr(C)]
struct VkApplicationInfo {
    s_type: u32,
    p_next: *const c_void,
    p_application_name: *const c_char,
    application_version: u32,
    p_engine_name: *const c_char,
    engine_version: u32,
    api_version: u32,
}

#[repr(C)]
struct VkInstanceCreateInfo {
    s_type: u32,
    p_next: *const c_void,
    flags: u32,
    p_application_info: *const VkApplicationInfo,
    enabled_layer_count: u32,
    pp_enabled_layer_names: *const *const c_char,
    enabled_extension_count: u32,
    pp_enabled_extension_names: *const *const c_char,
}

#[repr(C)]
struct VkPhysicalDevicePropertiesPrefix {
    api_version: u32,
    driver_version: u32,
    vendor_id: u32,
    device_id: u32,
    device_type: u32,
    device_name: [c_char; 256],
    pipeline_cache_uuid: [u8; 16],
    // Remaining limits + sparse properties fit well within 1024 bytes total.
    _padding: [u8; 1024],
}

fn contains_ascii_ci(haystack: &str, needle: &str) -> bool {
    haystack
        .to_ascii_lowercase()
        .contains(&needle.to_ascii_lowercase())
}

type VkCreateInstanceFn = unsafe extern "system" fn(
    *const VkInstanceCreateInfo,
    *const c_void,
    *mut *mut c_void,
) -> i32;
type VkDestroyInstanceFn = unsafe extern "system" fn(*mut c_void, *const c_void);
type VkEnumPhysFn =
    unsafe extern "system" fn(*mut c_void, *mut u32, *mut *mut c_void) -> i32;
type VkGetPropsFn =
    unsafe extern "system" fn(*mut c_void, *mut VkPhysicalDevicePropertiesPrefix);

unsafe fn probe_vulkan_devices(
    vk_create: VkCreateInstanceFn,
    vk_destroy: VkDestroyInstanceFn,
    vk_enum: VkEnumPhysFn,
    vk_props: VkGetPropsFn,
) -> (bool, String, u32) {
    let mut is_adreno = false;
    let mut best_name = String::new();
    let mut best_vendor = 0u32;

    let app_info = VkApplicationInfo {
        s_type: 0, // VK_STRUCTURE_TYPE_APPLICATION_INFO
        p_next: ptr::null(),
        p_application_name: b"EoH_Launcher\0".as_ptr() as *const c_char,
        application_version: 1,
        p_engine_name: b"EoH\0".as_ptr() as *const c_char,
        engine_version: 1,
        api_version: (1 << 22) | (0 << 12), // Vulkan 1.0 minimal probe
    };
    let ci = VkInstanceCreateInfo {
        s_type: 1, // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
        p_next: ptr::null(),
        flags: 0,
        p_application_info: &app_info,
        enabled_layer_count: 0,
        pp_enabled_layer_names: ptr::null(),
        enabled_extension_count: 0,
        pp_enabled_extension_names: ptr::null(),
    };

    let mut instance: *mut c_void = ptr::null_mut();
    if vk_create(&ci, ptr::null(), &mut instance) == 0 && !instance.is_null() {
        let mut count: u32 = 0;
        if vk_enum(instance, &mut count, ptr::null_mut()) == 0 && count > 0 {
            let capped = count.min(16) as usize;
            let mut devs: Vec<*mut c_void> = vec![ptr::null_mut(); capped];
            let mut actual = capped as u32;
            if vk_enum(instance, &mut actual, devs.as_mut_ptr()) >= 0 {
                for &dev in &devs[..actual as usize] {
                    let mut props: VkPhysicalDevicePropertiesPrefix = std::mem::zeroed();
                    vk_props(dev, &mut props);
                    let name = CStr::from_ptr(props.device_name.as_ptr())
                        .to_string_lossy()
                        .into_owned();
                    let adreno_match = props.vendor_id == QUALCOMM_VENDOR_ID
                        || contains_ascii_ci(&name, "adreno")
                        || contains_ascii_ci(&name, "qualcomm");
                    if best_name.is_empty() || adreno_match {
                        best_name = name;
                        best_vendor = props.vendor_id;
                    }
                    if adreno_match {
                        is_adreno = true;
                        break;
                    }
                }
            }
        }
        vk_destroy(instance, ptr::null());
    }
    (is_adreno, best_name, best_vendor)
}

#[cfg(target_os = "windows")]
fn detect_vulkan_gpu() -> (bool, String, u32) {
    unsafe {
        let dll_name: Vec<u16> = "vulkan-1.dll\0".encode_utf16().collect();
        let hmod = LoadLibraryW(dll_name.as_ptr());
        if hmod.is_null() {
            return (false, String::new(), 0);
        }

        let sym_create = GetProcAddress(hmod, b"vkCreateInstance\0".as_ptr());
        let sym_destroy = GetProcAddress(hmod, b"vkDestroyInstance\0".as_ptr());
        let sym_enum = GetProcAddress(hmod, b"vkEnumeratePhysicalDevices\0".as_ptr());
        let sym_props = GetProcAddress(hmod, b"vkGetPhysicalDeviceProperties\0".as_ptr());

        let result = if let (Some(fc), Some(fd), Some(fe), Some(fp)) =
            (sym_create, sym_destroy, sym_enum, sym_props)
        {
            probe_vulkan_devices(
                std::mem::transmute(fc),
                std::mem::transmute(fd),
                std::mem::transmute(fe),
                std::mem::transmute(fp),
            )
        } else {
            (false, String::new(), 0)
        };

        FreeLibrary(hmod);
        result
    }
}

#[cfg(not(target_os = "windows"))]
fn detect_vulkan_gpu() -> (bool, String, u32) {
    const RTLD_LAZY: i32 = 1;
    unsafe {
        let lib = dlopen(b"libvulkan.so.1\0".as_ptr() as *const c_char, RTLD_LAZY);
        if lib.is_null() {
            return (false, String::new(), 0);
        }

        let fc = dlsym(lib, b"vkCreateInstance\0".as_ptr() as *const c_char);
        let fd = dlsym(lib, b"vkDestroyInstance\0".as_ptr() as *const c_char);
        let fe = dlsym(lib, b"vkEnumeratePhysicalDevices\0".as_ptr() as *const c_char);
        let fp = dlsym(lib, b"vkGetPhysicalDeviceProperties\0".as_ptr() as *const c_char);

        let result = if !fc.is_null() && !fd.is_null() && !fe.is_null() && !fp.is_null() {
            probe_vulkan_devices(
                std::mem::transmute(fc),
                std::mem::transmute(fd),
                std::mem::transmute(fe),
                std::mem::transmute(fp),
            )
        } else {
            (false, String::new(), 0)
        };

        dlclose(lib);
        result
    }
}
