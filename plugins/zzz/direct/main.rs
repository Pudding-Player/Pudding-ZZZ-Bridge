mod backend;
mod mcp;

use backend::Backend;
use serde_json::{Value, json};
use std::io::{self, BufRead, Read, Write};

const MAX_INPUT: u64 = 128 * 1024;
const PROTOCOL: &str = "2025-11-25";

fn tool(name: &str, description: &str, properties: Value, required: &[&str]) -> Value {
    let read = name != "api.invoke";
    json!({"name":name,"description":description,
        "inputSchema":{"type":"object","properties":properties,"required":required,"additionalProperties":false},
        "annotations":{"readOnlyHint":read,"destructiveHint":!read,"idempotentHint":read}})
}

fn tools() -> Value {
    let search = json!({
        "query":{"type":"string","maxLength":128},
        "offset":{"type":"integer","minimum":0},
        "limit":{"type":"integer","minimum":1,"maximum":50}
    });
    let mut apps = search.clone();
    let mut methods = search.clone();
    methods["group"] =
        json!({"type":"string","description":"按目录返回的分组 ID 筛选，留空显示全部。"});
    let detail = json!({"methodId":{"type":"string","minLength":1,"maxLength":512}});
    let mut read = detail.clone();
    read["arguments"] =
        json!({"type":"object","description":"与宿主 inputSchema 完全相同的业务参数。"});
    let mut invoke = read.clone();
    invoke["catalogVersion"] = json!({"type":"string","minLength":1});
    apps["includeInternal"] = json!({"type":"boolean","default":true,"description":"包含未启用的应用。传 false 可仅查询已启用或有独立入口的应用。"});
    json!({"tools":[
        tool("connection.status","检查一条龙本机服务和运行状态。",json!({}),&[]),
        tool("connection.connect","重新连接已启动的一条龙本机服务。",json!({}),&[]),
        tool("connection.catalog","检索一条龙运行时接口和操作签名。",methods.clone(),&[]),
        tool("connection.describe","查看一条龙运行时接口的参数和来源。",detail.clone(),&["methodId"]),
        tool("api.search","从一条龙运行中的后端检索公开工具和操作签名。",methods,&[]),
        tool("api.describe","核对具体方法的运行时契约和调用限制。",detail,&["methodId"]),
        tool("api.read","调用当前宿主声明的只读接口，保留完整结构化结果。",read,&["methodId"]),
        tool("api.invoke","按当前目录版本执行任意已登记宿主工具或 operation，不自动重试。",invoke,&["methodId","catalogVersion"]),
        tool("status","查询一条龙服务就绪情况和最近一次运行状态。",json!({}),&[]),
        tool("catalog.search","按名称或 ID 搜索当前一条龙应用。",apps,&[]),
        tool("catalog.describe","查询指定应用的启用状态和独立运行配置。",json!({"appId":{"type":"string","minLength":1,"maxLength":256}}),&["appId"]),
        tool("operations.search","按名称或 ID 搜索一条龙公开的操作目录。",search,&[])
    ]})
}

fn call(client: &Backend, params: &Value) -> Result<Value, &'static str> {
    let args = params
        .get("arguments")
        .cloned()
        .unwrap_or_else(|| json!({}));
    let fields = args.as_object().ok_or("工具参数应为对象。")?;
    match params["name"].as_str() {
        Some("connection.status" | "connection.connect" | "status") if fields.is_empty() => {
            Ok(client.status())
        }
        Some("connection.catalog" | "api.search") => client.methods(args),
        Some("connection.describe" | "api.describe") if fields.len() == 1 => client.method(args),
        Some("api.read") => client.read(args),
        Some("api.invoke") => client.invoke(args),
        Some("catalog.search") => client.search(args, false),
        Some("operations.search") if !fields.contains_key("includeInternal") => {
            client.search(args, true)
        }
        Some("catalog.describe") if fields.len() == 1 => {
            let app_id = args["appId"]
                .as_str()
                .filter(|s| (1..=256).contains(&s.chars().count()))
                .ok_or("请提供应用 ID。")?;
            client.describe(app_id)
        }
        _ => Err("不支持该工具或参数。"),
    }
}

fn error(id: &Value, code: i32, msg: &str) -> Value {
    json!({"jsonrpc":"2.0","id":id,"error":{"code":code,"message":msg}})
}

fn reply(client: &Backend, request: Value) -> Option<Value> {
    let id = request.get("id")?;
    let params = &request["params"];
    let result = match request["method"].as_str() {
        Some("initialize") => {
            let version = match params["protocolVersion"].as_str() {
                Some(v @ ("2025-11-25" | "2025-06-18" | "2025-03-26" | "2024-11-05")) => v,
                _ => PROTOCOL,
            };
            json!({"protocolVersion":version,"capabilities":{"tools":{}},
                "serverInfo":{"name":"pudding-zzz-direct","version":env!("CARGO_PKG_VERSION")}})
        }
        Some("ping") => json!({}),
        Some("tools/list") => tools(),
        Some("tools/call") => match call(client, params) {
            Ok(v) => {
                json!({"content":[{"type":"text","text":v.to_string()}],"structuredContent":v,"isError":v["upstreamIsError"] == true})
            }
            Err(e) => json!({"content":[{"type":"text","text":e}],"isError":true}),
        },
        _ => return Some(error(id, -32601, "不支持该方法。")),
    };
    Some(json!({"jsonrpc":"2.0","id":id,"result":result}))
}

fn main() -> io::Result<()> {
    let client = Backend::new();
    let mut input = io::stdin().lock();
    let mut out = io::stdout().lock();
    let mut buf = Vec::new();
    loop {
        buf.clear();
        let bytes = input
            .by_ref()
            .take(MAX_INPUT + 1)
            .read_until(b'\n', &mut buf)?;
        if bytes == 0 {
            return Ok(());
        }
        let response = if bytes as u64 > MAX_INPUT {
            if !buf.ends_with(b"\n") {
                input.skip_until(b'\n')?;
            }
            Some(error(&Value::Null, -32600, "请求过长。"))
        } else {
            match serde_json::from_slice(&buf) {
                Ok(value) => reply(&client, value),
                Err(_) => Some(error(&Value::Null, -32700, "请求不是合法 JSON。")),
            }
        };
        if let Some(value) = response {
            serde_json::to_writer(&mut out, &value)?;
            out.write_all(b"\n")?;
            out.flush()?;
        }
    }
}
