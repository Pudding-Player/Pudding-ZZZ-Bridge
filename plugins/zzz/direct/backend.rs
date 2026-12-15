use serde::{Deserialize, Serialize, de::DeserializeOwned};
use serde_json::{Value, json};
use std::time::Duration;
use ureq::Agent;

#[path = "reflection.rs"]
mod reflection;

type Result<T> = std::result::Result<T, &'static str>;
const OFFLINE: &str = "无法连接一条龙，请先开启本机后端服务。";
const INVALID: &str = "一条龙服务返回了无法识别的数据。";

#[derive(Deserialize)]
struct Health {
    ok: bool,
    server: String,
    ready: bool,
}

#[derive(Deserialize, Serialize)]
#[serde(rename_all = "lowercase")]
enum RunState {
    Idle,
    Running,
    Success,
    Failed,
    Stopped,
}

#[derive(Deserialize)]
struct Status {
    state: RunState,
}

#[derive(Deserialize)]
struct Applications {
    applications: Vec<Application>,
}

// 仅投影官方公开的应用名称与开关，不传回实例、账号、运行日志或上游异常。
#[derive(Deserialize, Serialize)]
#[serde(rename_all(serialize = "camelCase"))]
struct Application {
    app_id: String,
    app_name: String,
    enabled_in_one_dragon: bool,
    in_standalone_list: bool,
    is_active_standalone: bool,
}

#[derive(Deserialize)]
struct Operations {
    operations: Vec<Operation>,
}

#[derive(Deserialize, Serialize)]
#[serde(rename_all(serialize = "camelCase"))]
struct Operation {
    op_id: String,
    class_name: String,
}

#[derive(Default, Deserialize)]
#[serde(default, rename_all = "camelCase", deny_unknown_fields)]
struct Search {
    query: String,
    include_internal: Option<bool>,
    offset: usize,
    limit: Option<usize>,
}

pub struct Backend {
    probe: Agent,
    catalog: Agent,
}

fn agent(timeout_ms: u64) -> Agent {
    Agent::config_builder()
        .proxy(None)
        .max_redirects(0)
        .timeout_global(Some(Duration::from_millis(timeout_ms)))
        .build()
        .into()
}

fn get<T: DeserializeOwned>(client: &Agent, path: &'static str, max: u64) -> Result<T> {
    let response = client
        .get(format!("http://127.0.0.1:23001{path}"))
        .header("Accept", "application/json")
        .call()
        .map_err(|_| OFFLINE)?;
    decode_http(response, max)
}

fn decode_http<T: DeserializeOwned>(
    mut response: ureq::http::Response<ureq::Body>,
    max: u64,
) -> Result<T> {
    if response.status() != 200 || response.body().mime_type() != Some("application/json") {
        return Err(INVALID);
    }
    let bytes = response
        .body_mut()
        .with_config()
        .limit(max)
        .read_to_vec()
        .map_err(|_| INVALID)?;
    serde_json::from_slice(&bytes).map_err(|_| INVALID)
}

impl Backend {
    pub fn new() -> Self {
        Self {
            // Pudding 的状态轮询最多等待 2.4 秒，两次读取合计须低于此值。
            probe: agent(900),
            catalog: agent(6000),
        }
    }

    fn check(&self) -> Result<RunState> {
        let health: Health = get(&self.probe, "/health", 4096)?;
        if !health.ok || health.server != "zzz_od" {
            return Err("当前服务不是绝区零一条龙后端。");
        }
        if !health.ready {
            return Err("一条龙后端尚未就绪。");
        }
        let status: Status = get(&self.probe, "/game/status", 64 * 1024)?;
        Ok(status.state)
    }

    pub fn status(&self) -> Value {
        match self.check() {
            Ok(state) => {
                json!({"mode":"official-http","connected":true,"ready":true,"state":state})
            }
            Err(reason) => {
                json!({"mode":"official-http","connected":false,"ready":false,"reason":reason})
            }
        }
    }

    fn applications(&self) -> Result<Vec<Application>> {
        self.check()?;
        let data: Applications = get(&self.catalog, "/game/applications", 2 * 1024 * 1024)?;
        Ok(data.applications)
    }

    pub fn describe(&self, app_id: &str) -> Result<Value> {
        self.applications()?
            .into_iter()
            .find(|app| app.app_id == app_id)
            .map(|app| json!({"application":app}))
            .ok_or("未找到指定应用。")
    }

    pub fn search(&self, args: Value, operations: bool) -> Result<Value> {
        let args: Search = serde_json::from_value(args).map_err(|_| "目录查询参数不正确。")?;
        let limit = args.limit.unwrap_or(20);
        if args.query.chars().count() > 128 || !(1..=50).contains(&limit) {
            return Err("关键词最多 128 字，每页可返回 1 到 50 项。");
        }
        let query = args.query.trim().to_lowercase();
        let matches = |s: &str| s.to_lowercase().contains(&query);
        let items: Vec<Value> = if operations {
            self.check()?;
            let data: Operations = get(&self.catalog, "/game/operations", 4 * 1024 * 1024)?;
            data.operations
                .into_iter()
                .filter(|op| matches(&op.op_id) || matches(&op.class_name))
                .map(|op| json!(op))
                .collect()
        } else {
            self.applications()?
                .into_iter()
                .filter(|app| {
                    args.include_internal.unwrap_or(true)
                        || app.in_standalone_list
                        || app.enabled_in_one_dragon
                })
                .filter(|app| matches(&app.app_id) || matches(&app.app_name))
                .map(|app| json!(app))
                .collect()
        };
        let total = items.len();
        let end = args.offset.saturating_add(limit).min(total);
        let page = &items[args.offset.min(total)..end];
        let field = if operations {
            "operations"
        } else {
            "applications"
        };
        Ok(json!({(field):page, "total":total, "nextOffset":(end<total).then_some(end)}))
    }
}
