// SPDX-License-Identifier: GPL-3.0-or-later
//! HTTPS requests for the mod browser, Trinity and launcher releases.
//! Both backends stream to a child process pipe or file so the caller can
//! keep tracking progress and cancel the download by stopping the child.
use std::path::Path;
use std::process::{Command, Stdio};

#[derive(Default)]
pub struct Get {
    pub max_bytes: u64,
    pub timeout: u32,
    pub stall: u32,
    pub retries: u32,
    pub github_api: bool,
}

impl Get {
    pub fn github(url: &str) -> Command {
        Self { timeout: 30, retries: 2, github_api: true, ..Default::default() }.command("fefw-launcher", url, None)
    }

    pub fn command(&self, agent: &str, url: &str, output: Option<&Path>) -> Command {
        #[cfg(windows)]
        if crate::webview2::wine() {
            if let Some(tools) = crate::package_tools() {
                let python = crate::setup::package_python(&tools);
                let mut c = crate::setup::python_cmd(&python);
                crate::setup::quiet(&mut c);
                c.arg("-B")
                    .arg(python.with_file_name("proton_http.py"))
                    .arg(agent)
                    .arg(url)
                    .arg(self.max_bytes.to_string())
                    .arg(self.timeout.to_string())
                    .arg(self.stall.to_string())
                    .arg(self.retries.to_string())
                    .arg(if self.github_api { "github" } else { "web" });
                if let Some(path) = output {
                    c.arg(path);
                }
                c.stdin(Stdio::null());
                return c;
            }
        }
        let mut c = Command::new(crate::update::system_tool("curl.exe"));
        crate::setup::quiet(&mut c);
        c.stdin(Stdio::null()).args([
            "--fail",
            "--location",
            "--max-redirs",
            "5",
            "--proto",
            "=https",
            "--proto-redir",
            "=https",
            "--silent",
            "--show-error",
            "--globoff",
            "--user-agent",
            agent,
        ]);
        if self.github_api {
            c.args(["--retry-all-errors", "--header", "Accept: application/vnd.github+json"]);
        }
        if self.retries > 0 {
            c.arg("--retry").arg(self.retries.to_string());
        }
        if self.timeout > 0 {
            c.arg("--max-time").arg(self.timeout.to_string());
        }
        if self.stall > 0 {
            c.args(["--speed-limit", "1024", "--speed-time"]).arg(self.stall.to_string());
        }
        if self.max_bytes > 0 {
            c.arg("--max-filesize").arg(self.max_bytes.to_string());
        }
        c.args(["--connect-timeout", "15"]);
        if let Some(path) = output {
            c.arg("--output").arg(path);
        }
        c.arg("--").arg(url);
        c
    }
}
