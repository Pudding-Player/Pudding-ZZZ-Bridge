//! 使用一条龙官方的 Streamable HTTP 接口。每次独立握手，关闭时只释放本次会话。
use crate::PROTOCOL;
use serde_json::{Value, json};
use ureq::{
    Agent, Body,
    http::{HeaderValue, Response},
};

type Result<T> = std::result::Result<T, &'static str>;
const URL: &str = "http://127.0.0.1:23001/mcp";
const ACCEPT: &str = "application/json, text/event-stream";
const ERROR: &str = "一条龙 MCP 服务没有返回有效的查询结果。";
const LIMIT: u64 = 2 * 1024 * 1024;

pub struct Session<'a> {
    transport: &'a Agent,
    session: Option<HeaderValue>,
    protocol: &'static str,
    next: u32,
}

fn decode(mut reply: Response<Body>, id: u32) -> Result<Value> {
    if reply.status() != 200 {
        return Err(ERROR);
    }
    let events = match reply.body().mime_type() {
        Some("text/event-stream") => true,
        Some("application/json") => false,
        _ => return Err(ERROR),
    };
    let bytes = reply
        .body_mut()
        .with_config()
        .limit(LIMIT)
        .read_to_vec()
        .map_err(|_| ERROR)?;
    let body = std::str::from_utf8(&bytes).map_err(|_| ERROR)?;
    let extract = |s: &str| {
        let value: Value = serde_json::from_str(s).ok()?;
        if value["jsonrpc"] != "2.0" || value["id"] != id || value.get("error").is_some() {
            return None;
        }
        value.get("result").cloned()
    };
    if !events {
        return extract(body).ok_or(ERROR);
    }
    // SSE 的多行 data 字段合并为一个 JSON-RPC 响应，略过通知。
    let mut data = String::new();
    for line in body.lines().chain(std::iter::once("")) {
        if line.is_empty() {
            if let Some(result) = extract(&data) {
                return Ok(result);
            }
            data.clear();
        } else if let Some(text) = line.strip_prefix("data:") {
            data.push_str(text);
            data.push('\n');
        }
    }
    Err(ERROR)
}

impl<'a> Session<'a> {
    pub fn open(transport: &'a Agent) -> Result<Self> {
        let mut session = Self {
            transport,
            session: None,
            protocol: PROTOCOL,
            next: 2,
        };
        let init = session.post(
            json!({"jsonrpc":"2.0","id":1,"method":"initialize","params":{
                "protocolVersion":PROTOCOL,
                "capabilities":{},
                "clientInfo":{"name":"pudding-zzz-direct","version":env!("CARGO_PKG_VERSION")}
            }}),
        )?;
        session.session = init.headers().get("Mcp-Session-Id").cloned();
        let result = decode(init, 1)?;
        if result["serverInfo"]["name"] != "zzz_od" || !result["capabilities"]["tools"].is_object()
        {
            return Err("一条龙 MCP 服务标识或能力不匹配。");
        }
        session.protocol = match result["protocolVersion"].as_str() {
            Some(PROTOCOL) => PROTOCOL,
            Some("2025-06-18") => "2025-06-18",
            Some("2025-03-26") => "2025-03-26",
            _ => return Err(ERROR),
        };
        let ack = session.post(json!({"jsonrpc":"2.0","method":"notifications/initialized"}))?;
        if !ack.status().is_success() {
            return Err(ERROR);
        }
        Ok(session)
    }

    fn post(&self, body: Value) -> Result<Response<Body>> {
        let mut builder = self
            .transport
            .post(URL)
            .header("Accept", ACCEPT)
            .header("Content-Type", "application/json");
        if body["method"] != "initialize" {
            builder = builder.header("MCP-Protocol-Version", self.protocol);
            if let Some(id) = &self.session {
                builder = builder.header("Mcp-Session-Id", id.clone());
            }
        }
        builder.send(body.to_string()).map_err(|_| ERROR)
    }

    fn request(&mut self, method: &'static str, params: Value) -> Result<Value> {
        let id = self.next;
        self.next += 1;
        let reply = self.post(json!({"jsonrpc":"2.0","id":id,"method":method,"params":params}))?;
        decode(reply, id)
    }

    pub fn tools(&mut self) -> Result<Vec<Value>> {
        let mut tools = Vec::new();
        let mut params = json!({});
        for _ in 0..8 {
            let page = self.request("tools/list", params)?;
            for tool in page["tools"].as_array().ok_or(ERROR)? {
                if !tool["name"].is_string() || tool["inputSchema"]["type"] != "object" {
                    return Err(ERROR);
                }
                tools.push(tool.clone());
            }
            let Some(cursor) = page["nextCursor"].as_str().filter(|s| !s.is_empty()) else {
                return Ok(tools);
            };
            params = json!({"cursor":cursor});
        }
        Err("一条龙工具目录分页数量异常。")
    }

    pub fn call(&mut self, name: &str, arguments: Value) -> Result<Value> {
        let response = self.request("tools/call", json!({"name":name,"arguments":arguments}))?;
        Ok(response)
    }
}

impl Drop for Session<'_> {
    fn drop(&mut self) {
        if let Some(id) = self.session.take() {
            let _ = self
                .transport
                .delete(URL)
                .header("Accept", ACCEPT)
                .header("MCP-Protocol-Version", self.protocol)
                .header("Mcp-Session-Id", id)
                .call();
        }
    }
}
