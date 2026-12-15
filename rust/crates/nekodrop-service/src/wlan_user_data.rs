// SPDX-License-Identifier: GPL-2.0-only
use crate::{storage::wide, tap_net::string, wlan::{self, child_element, element, escape, value}};
use std::{
    collections::BTreeMap,
    ptr::{null, null_mut},
};
use uuid::Uuid;
use windows_sys::Win32::{
    Foundation::{CloseHandle, LocalFree, HANDLE},
    Security::{Authorization::ConvertSidToStringSidW, GetTokenInformation, TokenUser, TOKEN_USER},
    System::Registry::*,
};
pub fn is_enterprise_profile(xml: &str) -> bool {
    value(xml, "useOneX").is_some_and(|v| v.trim().eq_ignore_ascii_case("true"))
}
#[repr(C)]
struct Session {
    id: u32,
    name: *const u16,
    state: i32,
}
#[link(name = "wtsapi32")]
extern "system" {
    fn WTSEnumerateSessionsW(
        server: usize,
        reserved: u32,
        version: u32,
        list: *mut *mut Session,
        count: *mut u32,
    ) -> i32;
    fn WTSQueryUserToken(id: u32, token: *mut HANDLE) -> i32;
    fn WTSFreeMemory(p: *mut Session);
}
#[link(name = "advapi32")]
extern "system" {
    fn ImpersonateLoggedOnUser(h: HANDLE) -> i32;
    fn RevertToSelf() -> i32;
}
struct Impersonation;
impl Drop for Impersonation {
    fn drop(&mut self) {
        if unsafe { RevertToSelf() } == 0 {
            std::process::abort()
        }
    }
}

#[repr(C)]
struct Credential {
    flags: u32,
    kind: u32,
    target: *mut u16,
    comment: *mut u16,
    last_written: [u32; 2],
    blob_size: u32,
    blob: *mut u8,
    persist: u32,
    attribute_count: u32,
    attributes: *mut core::ffi::c_void,
    target_alias: *mut u16,
    username: *mut u16,
}
#[link(name = "advapi32")]
extern "system" {
    fn CredReadW(target: *const u16, kind: u32, flags: u32, credential: *mut *mut Credential) -> i32;
    fn CredFree(credential: *mut Credential);
}
struct CredentialMemory(*mut Credential);
impl Drop for CredentialMemory {
    fn drop(&mut self) {
        unsafe { CredFree(self.0) }
    }
}

fn append_xml_utf16(out: &mut Vec<u16>, units: impl IntoIterator<Item = u16>) {
    for unit in units {
        let escape = match unit {
            38 => "&amp;",
            60 => "&lt;",
            62 => "&gt;",
            _ => {
                out.push(unit);
                continue;
            }
        };
        out.extend(escape.encode_utf16());
    }
}

fn is_peap_mschapv2(xml: &str) -> bool {
    let Some(config) = element(xml, "EapHostConfig") else {
        return false;
    };
    let outer = child_element(config, "EapMethod").and_then(|v| child_element(v, "Type"));
    let inner = child_element(config, "Config")
        .and_then(|v| child_element(v, "Eap"))
        .and_then(|v| child_element(v, "EapType"))
        .and_then(|v| child_element(v, "Eap"))
        .and_then(|v| child_element(v, "Type"));
    is_enterprise_profile(xml) && outer.map(str::trim) == Some("25") && inner.map(str::trim) == Some("26")
}

pub(crate) fn restore_saved_peap(id: Uuid, profile: &str) -> bool {
    let Ok(xml) = wlan::get_profile(id, profile, false) else {
        return false;
    };
    if !is_peap_mschapv2(&xml) {
        return false;
    }
    unsafe {
        #[link(name = "kernel32")]
        extern "system" { fn WTSGetActiveConsoleSessionId() -> u32; }
        let mut token = null_mut();
        if WTSQueryUserToken(WTSGetActiveConsoleSessionId(), &mut token) == 0 {
            return false;
        }
        let impersonated = ImpersonateLoggedOnUser(token);
        CloseHandle(token);
        if impersonated == 0 { return false; }
        let _guard = Impersonation;
        let mut raw = null_mut();
        let target = wide(&format!("NekoDrop/RTL8851BE/WLAN/{profile}"));
        if CredReadW(target.as_ptr(), 1, 0, &mut raw) == 0 || raw.is_null() {
            return false;
        }
        let credential = CredentialMemory(raw);
        let data = &*credential.0;
        if data.username.is_null() || data.blob.is_null() || data.blob_size == 0 || data.blob_size % 2 != 0 {
            return false;
        }
        let identity = string(data.username);
        let (domain, user) = identity.split_once('\\').unwrap_or(("", identity.as_str()));
        let domain = if domain.is_empty() { String::new() } else {
            format!("<LogonDomain>{}</LogonDomain>", escape(domain))
        };
        let blob = std::slice::from_raw_parts(data.blob, data.blob_size as usize);
        let prefix = format!(concat!(
            "<EapHostUserCredentials xmlns=\"http://www.microsoft.com/provisioning/EapHostUserCredentials\"><EapMethod>",
            "<Type xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">25</Type>",
            "<AuthorId xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">0</AuthorId></EapMethod><Credentials>",
            "<Eap xmlns=\"http://www.microsoft.com/provisioning/BaseEapUserPropertiesV1\"><Type>25</Type>",
            "<EapType xmlns=\"http://www.microsoft.com/provisioning/MsPeapUserPropertiesV1\">",
            "<Eap xmlns=\"http://www.microsoft.com/provisioning/BaseEapUserPropertiesV1\"><Type>26</Type>",
            "<EapType xmlns=\"http://www.microsoft.com/provisioning/MsChapV2UserPropertiesV1\">",
            "<Username>{}</Username><Password>"), escape(user));
        let suffix = format!("</Password>{domain}</EapType></Eap></EapType></Eap></Credentials></EapHostUserCredentials>");
        let mut request = Vec::with_capacity(prefix.len() + suffix.len() + blob.len() * 3 + 1);
        request.extend(prefix.encode_utf16());
        append_xml_utf16(&mut request, blob.chunks_exact(2).map(|b| u16::from_le_bytes([b[0], b[1]])));
        request.extend(suffix.encode_utf16());
        request.push(0);
        let ok = wlan::set_peap_user_data(id, profile, &request);
        for unit in &mut request { std::ptr::write_volatile(unit, 0); }
        ok
    }
}
type Values = BTreeMap<Vec<u16>, (u32, Vec<u8>)>;
trait Store {
    fn read(&self, id: Uuid) -> Option<Values>;
    fn write_empty(&mut self, id: Uuid, v: &Values) -> bool;
    fn delete(&mut self, id: Uuid) -> bool;
}
fn move_key(s: &mut dyn Store, from: Uuid, to: Uuid) -> bool {
    let Some(data) = s.read(from) else {
        return false;
    };
    from != to
        && !data.is_empty()
        && s.write_empty(to, &data)
        && s.read(to).as_ref() == Some(&data)
        && s.read(from).as_ref() == Some(&data)
        && s.delete(from)
}
struct Key(HKEY);
impl Drop for Key {
    fn drop(&mut self) {
        unsafe {
            RegCloseKey(self.0);
        }
    }
}
fn open(root: HKEY, name: &str, access: u32) -> Option<Key> {
    let mut h = null_mut();
    if unsafe { RegOpenKeyExW(root, wide(name).as_ptr(), 0, access, &mut h) } == 0 {
        Some(Key(h))
    } else {
        None
    }
}
impl Store for Key {
    fn read(&self, id: Uuid) -> Option<Values> {
        let k = open(self.0, &id.braced().to_string(), KEY_READ)?;
        let mut out = Values::new();
        for i in 0.. {
            let mut n = 16384;
            let mut name = vec![0u16; n as usize];
            let mut kind = 0;
            let mut len = 0;
            unsafe {
                match RegEnumValueW(
                    k.0,
                    i,
                    name.as_mut_ptr(),
                    &mut n,
                    null(),
                    &mut kind,
                    null_mut(),
                    &mut len,
                ) {
                    259 => return Some(out),
                    0 => {}
                    _ => return None,
                }
                if len > 16 * 1024 * 1024 {
                    return None;
                }
                name.truncate(n as usize);
                name.push(0);
                let mut data = vec![0; len as usize];
                if RegQueryValueExW(
                    k.0,
                    name.as_ptr(),
                    null(),
                    &mut kind,
                    data.as_mut_ptr(),
                    &mut len,
                ) != 0
                {
                    return None;
                }
                data.truncate(len as usize);
                out.insert(name, (kind, data));
            }
        }
        None
    }
    fn write_empty(&mut self, id: Uuid, v: &Values) -> bool {
        unsafe {
            let mut h = null_mut();
            let mut disposition = 0;
            if RegCreateKeyExW(
                self.0,
                wide(&id.braced().to_string()).as_ptr(),
                0,
                null(),
                0,
                KEY_READ | KEY_WRITE,
                null(),
                &mut h,
                &mut disposition,
            ) != 0
            {
                return false;
            }
            let k = Key(h);
            if disposition != REG_CREATED_NEW_KEY && !self.read(id).is_some_and(|d| d.is_empty()) {
                return false;
            }
            v.iter().all(|(name, (t, b))| {
                RegSetValueExW(k.0, name.as_ptr(), 0, *t, b.as_ptr(), b.len() as u32) == 0
            })
        }
    }
    fn delete(&mut self, id: Uuid) -> bool {
        unsafe { RegDeleteKeyW(self.0, wide(&id.braced().to_string()).as_ptr()) == 0 }
    }
}
unsafe fn migrate(token: HANDLE, from: Uuid, to: Uuid) -> bool {
    let mut buf = [0u64; 128];
    if GetTokenInformation(token, TokenUser, buf.as_mut_ptr().cast(), 1024, &mut 0) == 0 {
        return false;
    }
    let mut p = null_mut();
    if ConvertSidToStringSidW((*buf.as_ptr().cast::<TOKEN_USER>()).User.Sid, &mut p) == 0 {
        return false;
    }
    let sid = string(p);
    LocalFree(p.cast());
    // HKU is user writable. Never follow keys there with SYSTEM privileges.
    if ImpersonateLoggedOnUser(token) == 0 {
        return false;
    }
    let _guard = Impersonation;
    open(
        HKEY_USERS,
        &format!(r"{sid}\Software\Microsoft\Wlansvc\UserData\Profiles"),
        KEY_READ | KEY_WRITE,
    )
    .is_some_and(|mut k| move_key(&mut k, from, to))
}
pub fn move_user_data(from: Uuid, to: Uuid) -> usize {
    unsafe {
        let mut p = null_mut();
        let mut n = 0;
        let mut moved = 0;
        if WTSEnumerateSessionsW(0, 0, 1, &mut p, &mut n) == 0 {
            return 0;
        }
        for i in 0..n {
            let mut token = null_mut();
            if WTSQueryUserToken((*p.add(i as usize)).id, &mut token) != 0 {
                moved += migrate(token, from, to) as usize;
                CloseHandle(token);
            }
        }
        WTSFreeMemory(p);
        moved
    }
}
#[cfg_attr(test, test)]
pub fn selftest() {
    assert!(is_enterprise_profile("<x:useOneX> TRUE </x:useOneX>"));
    assert!(!is_enterprise_profile("not xml"));
    assert!(!is_enterprise_profile("<useOneX>false</useOneX>"));
    let peap = concat!(
        "<WLANProfile><useOneX>true</useOneX><EapHostConfig>",
        "<EapMethod><Type>25</Type></EapMethod>",
        "<Config><Eap><Type>25</Type><EapType>",
        "<Eap><Type>26</Type></Eap>",
        "</EapType></Eap></Config></EapHostConfig></WLANProfile>"
    );
    assert!(is_peap_mschapv2(peap));
    assert!(!is_peap_mschapv2(&peap.replace("<Type>26", "<Type>13")));
    struct Mock(BTreeMap<Uuid, Values>, bool);
    impl Store for Mock {
        fn read(&self, id: Uuid) -> Option<Values> {
            self.0.get(&id).cloned()
        }
        fn write_empty(&mut self, id: Uuid, v: &Values) -> bool {
            if self.0.contains_key(&id) {
                return false;
            }
            self.0
                .insert(id, if self.1 { Values::new() } else { v.clone() });
            true
        }
        fn delete(&mut self, id: Uuid) -> bool {
            self.0.remove(&id).is_some()
        }
    }
    let [a, b, c, d] = std::array::from_fn(|_| Uuid::new_v4());
    let val = |v| Values::from([(wide("MSMUserData"), (REG_BINARY, v))]);
    let mut s = Mock(
        BTreeMap::from([(a, val(vec![1, 2, 3])), (c, val(vec![9]))]),
        false,
    );
    assert!(move_key(&mut s, a, b));
    assert!(!move_key(&mut s, a, b));
    assert!(!move_key(&mut s, b, c));
    assert_eq!(s.read(c), Some(val(vec![9])));
    s.1 = true;
    assert!(!move_key(&mut s, b, d));
    assert_eq!(s.read(b), Some(val(vec![1, 2, 3])));
}
