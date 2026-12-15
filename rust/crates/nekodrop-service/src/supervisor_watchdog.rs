// SPDX-License-Identifier: GPL-2.0-only
use super::*;
use crate::control_parser::normalize_radio_line;
fn age(now: Instant, t: Instant) -> Duration {
    now.saturating_duration_since(t)
}
fn seconds(n: u64) -> Duration {
    Duration::from_secs(n)
}
fn bss(v: &Value) -> Option<WifiAp> {
    let ssid = v["ssid"].as_str().map(str::to_owned).or_else(|| {
        Some(String::from_utf8_lossy(&hex::decode(v["ssid_hex"].as_str()?).ok()?).into_owned())
    })?;
    let bssid = v["bssid"].as_str().filter(|v| !v.is_empty())?;
    Some(WifiAp::new(
        ssid,
        bssid,
        v["channel"].as_i64()?.try_into().ok()?,
        v["dbm"].as_i64()?.try_into().ok()?,
        v["security"].as_str().unwrap_or(""),
    ))
}
fn event(text: &str) -> Value {
    if text.starts_with('{') {
        return serde_json::from_str(text).unwrap_or_default();
    }
    if text.contains("transmitting allowed here") {
        return json!({"event":"channel","state":"active"});
    }
    let Some(rest) = text.strip_prefix("event: ") else {
        return Value::Null;
    };
    let (kind, arg) = rest.split_once(' ').unwrap_or((rest, ""));
    match kind {
        "bss" => {
            let f: Vec<_> = arg.split(' ').collect();
            if f.len() != 5 {
                return Value::Null;
            }
            json!({"event":"bss","bssid":f[0],"channel":f[1].parse::<i32>().ok(),"dbm":f[2].parse::<i32>().ok(),"security":f[3],"ssid_hex":f[4]})
        }
        "wifi" => json!({"event":"wifi","state":arg}),
        "wifi-unsupported" => json!({"event":"wifi","state":"unsupported","reason":arg}),
        "wifi-yield" => json!({"event":"wifi_yield","on":arg=="on"}),
        "channel" => json!({"event":"channel","state":arg.split_whitespace().last()}),
        "peer-country" | "country" => json!({"event":"peer","country":arg}),
        "peer-sequence" => {
            json!({"event":"peer","sequence":arg.split_once(' ').map(|(_,s)|s.split(',').filter_map(|n|n.trim().parse::<i32>().ok()).collect::<Vec<_>>())})
        }
        "peer-channel" => json!({"event":"peer","channel":arg.parse::<i32>().ok()}),
        "scan-started" | "scan-done" | "scan-interrupted" => {
            json!({"event":"scan","state":&kind[5..],"reason":arg})
        }
        _ => Value::Null,
    }
}
impl SupervisorInner {
    fn awdl_line(&mut self, line: &str, now: Instant) {
        let count = |pattern| {
            line.split_once(pattern).and_then(|(_, v)| {
                v.split_whitespace()
                    .next()?
                    .trim_end_matches(',')
                    .parse::<u64>()
                    .ok()
            })
        };
        let unicast = count("| unicast rx ");
        if let Some(v) = unicast {
            if self.rt.unicast.replace(v).is_some_and(|old| old < v) {
                self.last_use = now
            }
        }
        if line.contains("| rx action ") {
            if let Some(v) = count(", data ") {
                if self.rt.awdl_data.replace(v).is_some_and(|old| old < v) {
                    self.last_data = now;
                    if unicast.is_none() {
                        self.last_use = now
                    }
                }
            }
        }
    }
    fn fault(&mut self, detail: String, now: Instant) {
        self.state = RadioState::Error;
        self.detail = detail;
        self.mode_changing = false;
        if self.rt.hold || self.rt.retries >= 5 {
            if !self.rt.hold {
                if self.detail.to_ascii_lowercase().contains("dma")
                    || self.detail.contains("lockable 4 KiB")
                {
                    self.rt.dma_until = Some(now + seconds(60))
                }
                self.note(format!("last failure: {}", self.detail));
                self.detail = "the radio keeps failing".into()
            }
            self.note(format!("{}; giving the card back", self.detail));
            self.rt.hold = true;
            self.stop()
        } else {
            let wait = (5u64 << self.rt.retries).min(30);
            self.note(format!(
                "start failed: {}; trying again in {wait} s",
                self.detail
            ));
            self.rt.retry_at = Some(now + seconds(wait))
        }
    }
    fn fallback(&self, now: Instant) -> bool {
        AwdlChannelPolicy::quiet_channel_fallback(
            self.channel,
            self.config.peer_visits_149,
            age(now, self.last_awdl_heard),
            age(now, self.started_at),
            age(now, self.last_data),
            self.rx_awdl > 0,
            self.config.pin_channel,
        )
    }
    /// Looks after the card once Windows has woken; true when that queued work.
    fn wake_up(&mut self, at: Instant) -> bool {
        if self.rt.shutdown || self.rt.stopping {
            return false;
        }
        if !self.rt.wanted {
            // Sleep can revive a card that had fallen off the PCIe bus (#338).
            if self.config.card_off_bus {
                self.queue(Work::Return)
            }
            return self.config.card_off_bus;
        }
        // Windows reports one wake more than once, and a little late.
        if self.state == RadioState::Off || at < self.started_at + seconds(5) {
            return false;
        }
        if self.rt.retained {
            self.stop()
        } else {
            self.rt.retries = 0;
            self.rt.failures = 0;
            self.relaunch()
        }
        self.rt.pending.is_some()
    }
    fn watch(&mut self, now: Instant, radio: bool, awdl: bool, tap: bool, wired: bool) {
        if self.rt.pending.is_some() {
            return;
        }
        if self.rt.woke.take().is_some_and(|at| self.wake_up(at)) {
            return;
        }
        if let Some(t) = self.rt.retry_at {
            if now >= t {
                if self.rt.stopping {
                    self.queue(Work::Return)
                } else if self.rt.wanted {
                    self.rt.retries += 1;
                    self.relaunch()
                }
            }
            return;
        }
        if !self.rt.wanted {
            return;
        }
        if let Some((resume, version, start)) = self.rt.switch {
            if !radio || !tap || self.wifi != "connected" || age(now, start) >= seconds(5) {
                self.switch_failed()
            } else if awdl_pipe_confirmed(
                resume,
                self.awdl_attached,
                true,
                version,
                self.rt.version,
            ) && resume == awdl
            {
                self.switched(resume)
            }
            return;
        }
        if self.rt.retained {
            if !radio || self.wifi != "connected" {
                self.stop()
            }
            return;
        }
        if !radio
            || self.state == RadioState::On && !awdl
            || self.state == RadioState::Starting && age(now, self.started_at) > seconds(60)
        {
            self.fault(
                if !radio {
                    "radio exited"
                } else if !awdl {
                    "awdld exited"
                } else {
                    "radio startup timed out"
                }
                .into(),
                now,
            );
            return;
        }
        if self.state != RadioState::On {
            return;
        }
        if age(now, self.started_at) > seconds(120) {
            self.rt.retries = 0
        }
        if self.scanning
            && self
                .rt
                .scan_start
                .is_some_and(|t| age(now, t) > seconds(30))
        {
            self.scanning = false;
            self.rt.rows.clear()
        }
        if !self.visible_panels.is_empty() {
            self.last_use = now
        }
        let quick = self.config.quick_release_ondemand && self.rt.quick.is_some_and(|t| now >= t);
        if self.effective_mode() == NetMode::OnDemand
            && (quick
                || age(now, self.last_use)
                    > seconds(self.config.idle_seconds.clamp(15, 600) as u64))
        {
            self.note(if quick {
                "stopping: the transfer is done"
            } else {
                "stopping: idle"
            });
            self.passive_wake_gate.begin_hand_back(now, quick);
            self.stop();
            return;
        }
        // The fixed-channel backend cannot scan or follow another AWDL peer.
        // Give its station time to retry authentication, then return to Windows.
        if self.rt.station && self.rt.card.as_ref().is_some_and(|c| c.profile.is_rtl8851be()) {
            let since = self.rt.down.unwrap_or(self.started_at).max(self.started_at);
            if self.wifi != "connected" && age(now, since) >= seconds(30) {
                self.station_unavailable("station-timeout");
            }
            return;
        }
        if self.config.pin_channel == 0 {
            let passive = self.traits().passive_channel_fallback
                && self.rt.passive.is_some_and(|t| age(now, t) >= seconds(30))
                && self.channel > 14
                && self.rx_to_us == 0
                && self.wifi != "connected";
            if passive || self.fallback(now) {
                self.rt.peer = None;
                self.rt.avoid5 = true;
                self.config.peer_channel = 0;
                self.note(format!(
                    "channel {} is not usable here; moving to 6",
                    self.channel
                ));
                self.queue(Work::Launch(6));
                return;
            }
            if let Some((ch, t)) = self.rt.peer {
                if ch != self.channel
                    && AwdlChannelPolicy::channel_move_ready(
                        matches!(self.channel, 44 | 149),
                        age(now, self.last_data),
                        age(now, t),
                        age(now, self.started_at),
                        age(now, self.last_awdl_heard),
                    )
                {
                    self.note(format!("peer uses channel {ch}; moving there"));
                    self.queue(Work::Launch(ch));
                    return;
                }
            }
        }
        let delay = if self.traits().slow_scan {
            (30u64 << self.rt.slow_scans.min(4)).min(300)
        } else {
            30
        };
        if !wired
            && self.effective_mode() == NetMode::Concurrent
            && !self.rt.user_off
            && self.wifi != "connected"
            && !self.scanning
            && self.rt.down.is_none_or(|t| age(now, t) > seconds(20))
            && self.rt.scan_at.is_none_or(|t| age(now, t) > seconds(delay))
            && (!self.traits().slow_scan
                || age(now, self.last_use) > seconds(10)
                    && self
                        .rt
                        .known
                        .all()
                        .iter()
                        .any(|k| k.has_key() && k.auto_connect))
        {
            if self.traits().slow_scan {
                self.rt.slow_scans = (self.rt.slow_scans + 1).min(4)
            }
            self.scan("", true, now)
        }
    }
}
impl Supervisor {
    pub fn ingest_radio_line(&self, line: &str, now: Instant) -> Vec<RadioControlEvent> {
        let text = normalize_radio_line(line).trim();
        let v = event(text);
        let mut parsed = if text.starts_with("event: ") {
            parse_radio_line(&v.to_string())
        } else {
            parse_radio_line(line)
        };
        if let Some(mac) = crate::tap_mac::mt7925_firmware_mac(text) {
            parsed.push(RadioControlEvent::FactoryMac { mac })
        }

        let wired = v["state"] == "done" && self.hw.wired();
        let mut s = self.lock();
        let mut save = false;
        let mut changed = false;
        match v["event"].as_str() {
            Some("bss") => {
                if let Some(ap) =
                    bss(&v).filter(|a| selection::supports(a, s.caps.station_on_24ghz))
                {
                    s.rt.rows.push(ap)
                }
            }
            // This backend has a fixed, explicitly selected Japan channel.
            Some("peer") if !s.rt.card.as_ref().is_some_and(|c| c.profile.is_rtl8851be()) => {
                if let Some(country) = v["country"].as_str().filter(|c| c.len() == 2) {
                    if s.config.country != country {
                        s.config.country = country.into();
                        changed = true;
                        save = true
                    }
                }
                if v["sequence"]
                    .as_array()
                    .is_some_and(|a| a.contains(&json!(149)))
                    || v["channel"] == 149
                {
                    s.config.peer_visits_149 = true;
                    save = true
                }
                if let Some(ch @ (44 | 149)) = v["channel"].as_i64() {
                    let ch = ch as i32;
                    if s.config.pin_channel == 0 && !s.rt.avoid5 {
                        if s.rt.peer.is_none_or(|p| p.0 != ch) {
                            s.rt.peer = Some((ch, now))
                        }
                        if s.channel == ch {
                            s.config.peer_channel = ch;
                            save = true
                        }
                    }
                }
            }
            Some("channel") => {
                if v["state"] == "active" {
                    s.rt.passive = None
                } else if v["state"] == "passive" {
                    s.rt.passive = Some(now)
                }
            }
            Some("wifi_yield") => s.rt.yield_until = Some(now + seconds(30)),
            _ => {}
        }
        for ev in &parsed {
            use RadioControlEvent::*;
            match ev {
                Ready { channel } => {
                    if s.state != RadioState::On {
                        s.last_use = now
                    }
                    s.state = RadioState::On;
                    s.mode_changing = false;
                    s.rt.retry_at = None;
                    if s.config.card_off_bus {
                        s.config.card_off_bus = false;
                        save = true
                    }
                    if let Some(ch) = channel {
                        s.channel = *ch
                    }
                    if let Some(name) = s.rt.pending_scan.take() {
                        s.rt.down = None;
                        let background = s.rt.pending_join.is_none();
                        s.scan(&name, background, now)
                    }
                    changed = true;
                }
                Channel { channel } => {
                    s.channel = *channel;
                    changed = true
                }
                Client { attached } => {
                    s.awdl_attached = *attached;
                    s.rt.version += 1
                }
                FactoryMac { mac } => {
                    if let Some(c) = &s.rt.card {
                        let id = c.instance_id.clone();
                        s.config.hardware_mac_card = id;
                        s.config.hardware_mac = mac.clone();
                        save = true
                    }
                }
                Wifi { state } => {
                    s.wifi_state(state, v["reason"].as_str().unwrap_or(""), now);
                    changed = true;
                    save |= state == "unsupported"
                }
                Scan { state, frames } => {
                    if let Some(f) = frames {
                        s.rx_deaf.scanned(*f)
                    }
                    match state.as_deref() {
                        Some("done") => {
                            s.after_scan(now, wired);
                            changed = true;
                            save |= s.rt.stopping
                        }
                        Some("interrupted") => {
                            s.scanning = false;
                            s.rt.rows.clear();
                            if let Some(pc) = s.rt.pending_join.take() {
                                if v["reason"] == "air-drop" {
                                    s.scan(pc["ssid"].as_str().unwrap_or(""), false, now);
                                    s.rt.pending_join = Some(pc)
                                } else {
                                    s.wifi_error =
                                        "could not return to the AirDrop channel during the scan"
                                            .into()
                                }
                            }
                            changed = true
                        }
                        _ => {}
                    }
                }
                Stats {
                    rx_frames,
                    rx_to_us,
                    rx_awdl,
                    tx_submitted,
                    tx_done,
                    tx_failed,
                } => {
                    if let Some(n) = rx_to_us {
                        if *n > s.rx_to_us {
                            s.last_data = now;
                            s.last_use = now
                        }
                        s.rx_to_us = *n
                    }
                    if let Some(n) = rx_awdl {
                        if *n > s.rx_awdl {
                            s.last_awdl_heard = now
                        }
                        s.rx_awdl = *n
                    }
                    let ch = s.channel;
                    if let Some(n) = rx_frames {
                        changed |= s.rx_deaf.observe(*n, ch, now)
                    }
                    if let (Some(sub), Some(done)) = (tx_submitted, tx_done) {
                        if s.state == RadioState::On
                            && s.rt.wanted
                            && s.tx_stall.observe(*sub, *done, tx_failed.unwrap_or(0), now)
                        {
                            if ch > 14
                                && s.config.ax201_sof_narrow_149.is_none()
                                && s.rt.card.as_ref().is_some_and(|c| {
                                    crate::card_catalog::is_ax201_sof_hr_7a70(&c.profile)
                                })
                            {
                                s.config.ax201_sof_narrow_149 = Some(true);
                                save = true;
                                s.rt.stall = Some(now);
                                s.note(format!(
                                    "AX201 (SoF/HR2 7A70) stopped sending at 80 MHz; switching channel {ch} to 20 MHz"
                                ));
                                s.queue(Work::Launch(ch));
                                changed = true;
                            } else {
                                let again = s.rt.stall.is_some_and(|t| {
                                    age(now, t) < AwdlChannelPolicy::TX_STALL_COOLDOWN
                                });
                                let next = AwdlChannelPolicy::tx_stall_channel(
                                    ch,
                                    s.config.start_channel,
                                    s.config.pin_channel,
                                    again,
                                );
                                if next > 0 {
                                    s.rt.stall = Some(now);
                                    s.note(format!(
                                        "the radio stopped sending; restarting it on channel {next}"
                                    ));
                                    s.queue(Work::Launch(next));
                                    changed = true
                                }
                            }
                            s.tx_stall.reset()
                        }
                    }
                }
                Fault { kind, detail } => {
                    let mut msg = detail.clone();
                    if kind == "off_bus" {
                        s.config.card_off_bus = true;
                        save = true;
                        s.rt.hold = true
                    }
                    if kind == "early_firmware"
                        && (!s.traits().early_firmware_fault
                            || age(now, s.started_at) > seconds(30))
                    {
                        continue;
                    }
                    if kind == "early_firmware" {
                        s.rt.hold = true;
                        msg =
                            "The Wi-Fi firmware stopped during startup. Select Retry to try again."
                                .into()
                    }
                    s.fault(msg, now);
                    changed = true
                }
            }
        }
        if save {
            self.save(&s)
        }
        drop(s);
        if changed {
            self.publish()
        }
        parsed
    }
    pub fn tick(&self, now: Instant) {
        let _gate = self.worker.lock().unwrap_or_else(|e| e.into_inner());
        let before = self.snapshot();
        for output in self.hw.output() {
            {
                let mut s = self.lock();
                if output.generation != s.rt.generation {
                    continue;
                }
                if !s.rt.wanted
                    || s.rt.retry_at.is_some()
                    || matches!(s.rt.pending, Some(Work::Launch(_) | Work::Return))
                {
                    if output.radio
                        && parse_radio_line(&output.line).iter().any(
                            |v| matches!(v,RadioControlEvent::Fault{kind,..} if kind=="off_bus"),
                        )
                    {
                        s.config.card_off_bus = true;
                        self.save(&s)
                    }
                    continue;
                }
                if !output.radio {
                    s.awdl_line(&output.line, now)
                }
            }
            self.log(&format!(
                "{}: {}",
                if output.radio { "radio" } else { "awdld" },
                output.line
            ));
            if output.radio {
                self.ingest_radio_line(&output.line, now);
            }
        }
        let (need, check) = {
            let s = self.lock();
            (
                s.rt.wanted && s.rt.pending.is_none(),
                s.config.station_tap_id.filter(|_| s.rt.switch.is_some()),
            )
        };
        let radio = need && self.hw.alive(true);
        let mut awdl = need && self.hw.alive(false);
        let start = {
            let s = self.lock();
            need && radio
                && !awdl
                && (s.state == RadioState::On
                    || s.state == RadioState::Starting && age(now, s.started_at) >= seconds(10))
                && s.rt.switch.is_none()
                && !s.rt.retained
                && s.rt.retry_at.is_none()
                && !s.rt.awdl_started
        };
        if start {
            match self.start_awdl() {
                Ok(()) => {
                    self.lock().rt.awdl_started = true;
                    awdl = true
                }
                Err(e) => self.lock().fault(e, now),
            }
        }
        let tap = check.is_some_and(|id| self.hw.has_gateway(id));
        let should_scan = {
            let s = self.lock();
            s.rt.wanted
                && s.state == RadioState::On
                && s.effective_mode() == NetMode::Concurrent
                && s.wifi != "connected"
                && !s.rt.user_off
                && !s.scanning
                && s.rt.scan_at.is_none_or(|t| age(now, t) > seconds(30))
                && s.rt.down.is_none_or(|t| age(now, t) > seconds(20))
        };
        let wired = should_scan && self.hw.wired();
        let woke = self.lock().rt.woke.is_some();
        self.lock().watch(now, radio, awdl, tap, wired);
        if woke && self.lock().rt.pending.is_some() {
            self.log("Windows woke from sleep; checking the Wi-Fi card again")
        }
        self.probe(now);
        self.log_notes();
        let (work, epoch, commands) = {
            let mut s = self.lock();
            (
                s.rt.pending.take(),
                s.rt.epoch,
                std::mem::take(&mut s.rt.commands),
            )
        };
        for cmd in commands {
            if self.lock().rt.epoch == epoch {
                self.hw.command(&cmd)
            }
        }
        let result = match work {
            Some(Work::Launch(ch)) => {
                self.lock().rt.awdl_started = false;
                self.launch(epoch, ch, now)
            }
            Some(Work::Return) => self.hand_back(epoch, now),
            Some(Work::Switch(resume)) => {
                self.switch(epoch, resume, now);
                Ok(())
            }
            None => Ok(()),
        };
        if let Err(e) = result {
            self.log(&e);
            let mut s = self.lock();
            if s.rt.epoch == epoch {
                if work == Some(Work::Return) {
                    s.rt.proxy_ready = false;
                    s.state = RadioState::Error;
                    s.rt.stopping = false;
                    s.rt.quit_return = false;
                    s.mode_changing = false;
                    s.detail = e
                } else {
                    s.fault(e, now)
                }
            }
        }
        self.log_notes();
        let snap = self.snapshot();
        if snap != before {
            self.emit_change(&snap)
        }
    }
}
