// SPDX-License-Identifier: GPL-2.0

fn env_string(name: &str) -> String {
    match std::env::var(name) {
        Ok(value) => value,
        Err(std::env::VarError::NotPresent) => String::new(),
        Err(std::env::VarError::NotUnicode(_)) => {
            panic!("{name} is not valid UTF-8");
        }
    }
}

fn env_truthy(name: &str) -> bool {
    let value = env_string(name);
    match value.trim().to_ascii_lowercase().as_str() {
        "1" | "true" | "yes" => true,
        "" | "0" | "false" | "no" => false,
        other => panic!("invalid boolean value for {name}: {other:?}"),
    }
}

fn main() {
    let mut bpf_cflags =
        std::env::var("BPF_EXTRA_CFLAGS_POST_INCL").unwrap_or_else(|_| "-mcpu=v3".to_owned());

    let profile = env_string("SCX_FCP_BUILD");
    let profile = profile.trim();
    if !matches!(profile, "" | "default" | "named" | "zero-hint") {
        panic!(
            "invalid SCX_FCP_BUILD value {profile:?}; expected one of: \
             default, named, zero-hint (deprecated alias of default)"
        );
    }

    println!("cargo:rerun-if-env-changed=SCX_FCP_BUILD");
    println!("cargo:rerun-if-env-changed=SCX_FCP_NO_TOKEN");
    println!("cargo:rerun-if-env-changed=SCX_FCP_NO_FANOUT_CAP");
    println!("cargo:rerun-if-env-changed=SCX_FCP_ANDROID_61");
    println!("cargo:rerun-if-changed=../../k6.1");

    let no_token = env_truthy("SCX_FCP_NO_TOKEN");
    let no_fanout = env_truthy("SCX_FCP_NO_FANOUT_CAP");
    let android_61 = env_truthy("SCX_FCP_ANDROID_61");
    if profile == "named" && (no_token || no_fanout) {
        panic!(
            "SCX_FCP_BUILD={profile} cannot be combined with SCX_FCP_NO_TOKEN \
             or SCX_FCP_NO_FANOUT_CAP"
        );
    }

    let k61_tree = std::env::var_os("CARGO_MANIFEST_DIR")
        .map(|d| std::path::PathBuf::from(d).join("../../k6.1").is_dir())
        .unwrap_or(false);
    if k61_tree || android_61 {
        bpf_cflags.push_str(" -DSCX_FCP_ANDROID_61");
    }

    match profile {
        "named" => bpf_cflags.push_str(" -DSCX_FCP_NAMED"),
        "zero-hint" => {
            println!("cargo:warning=SCX_FCP_BUILD=zero-hint is deprecated; use default or unset");
            bpf_cflags.push_str(" -DSCX_FCP_ZERO_HINT");
        }
        "" | "default" => bpf_cflags.push_str(" -DSCX_FCP_ZERO_HINT"),
        _ => unreachable!(),
    }
    if no_token {
        bpf_cflags.push_str(" -DSCX_FCP_NO_TOKEN");
    }
    if no_fanout {
        bpf_cflags.push_str(" -DSCX_FCP_NO_FANOUT_CAP");
    }

    let profile_name = if matches!(profile, "" | "zero-hint") {
        "default"
    } else {
        profile
    };
    println!("cargo:rustc-env=SCX_FCP_BUILD_PROFILE={profile_name}");

    unsafe {
        std::env::set_var("BPF_EXTRA_CFLAGS_POST_INCL", bpf_cflags);
    }
    scx_cargo::BpfBuilder::new()
        .unwrap()
        .enable_intf("src/bpf/intf.h", "bpf_intf.rs")
        .enable_skel("src/bpf/main.bpf.c", "bpf")
        .build()
        .unwrap();
}
