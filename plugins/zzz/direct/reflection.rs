//! 只从运行中的官方服务发现契约。发现一个方法不等于允许执行它。
use super::{Backend, INVALID, OFFLINE, Result, decode_http, get};
use crate::mcp::Session;
use serde::Deserialize;
use serde_json::{Value, json};
use sha2::{Digest, Sha256};

const NO_METHOD: &str = "当前一条龙服务没有公开这个方法。";
const BLOCKED: &str = "该方法会改变宿主，请通过 api.invoke 并携带当前目录版本调用。";
const MCP_SOURCE: &str = "POST /mcp tools/list";
const MCP_CALL: &str = "POST /mcp tools/call";
const OPS_SOURCE: &str = "GET /game/operations";
const DESC_SOURCE: &str = "GET /game/operations/describe";

#[derive(Default, Deserialize)]
#[serde(default, deny_unknown_fields)]
struct Filter {
    query: String,
    group: String,
    offset: usize,
    limit: Option<usize>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase", deny_unknown_fields)]
struct Invocation {
    method_id: String,
    #[serde(default)]
    arguments: Option<Value>,
    #[serde(default)]
    catalog_version: Option<String>,
}

fn method_id(request: &Value) -> Result<&str> {
    request["methodId"]
        .as_str()
        .filter(|s| !s.is_empty() && s.chars().count() <= 512)
        .ok_or(NO_METHOD)
}

fn fetch_operations(backend: &Backend) -> Result<Vec<Value>> {
    let payload: Value = get(&backend.catalog, "/game/operations", 4 * 1024 * 1024)?;
    let entries = payload["operations"].as_array().ok_or(INVALID)?;
    if entries
        .iter()
        .any(|item| !item["op_id"].is_string() || !item["params"].is_array())
    {
        return Err(INVALID);
    }
    Ok(entries.clone())
}

fn read_only(tool: &Value, args: &Value) -> bool {
    tool["annotations"]["readOnlyHint"] == true
        && tool["annotations"]["destructiveHint"] != true
        && tool["name"] != "capture_game_screen"
        && !(tool["name"] == "analyze_screen" && args["save_image"] == true)
}

fn version(tools: &[Value], operations: &[Value]) -> Result<String> {
    let bytes = serde_json::to_vec(&(tools, operations)).map_err(|_| INVALID)?;
    Ok(format!("{:x}", Sha256::digest(bytes)))
}

fn redact(value: &mut Value) {
    match value {
        Value::Object(fields) => {
            for (key, value) in fields {
                let name = key.to_ascii_lowercase();
                if [
                    "password", "passwd", "token", "secret", "cookie", "api_key", "apikey",
                ]
                .iter()
                .any(|part| name.contains(part))
                {
                    if !value.is_boolean() && !value.is_null() {
                        *value = json!({"redacted":true});
                    }
                } else {
                    redact(value);
                }
            }
        }
        Value::Array(items) => {
            for item in items {
                redact(item);
            }
        }
        _ => {}
    }
}

fn summary(text: &str) -> String {
    text.lines()
        .map(str::trim)
        .find(|s| !s.is_empty())
        .unwrap_or("")
        .chars()
        .take(220)
        .collect()
}

fn schema_type(field: &Value) -> String {
    if let Some(s) = field["type"].as_str() {
        return s.to_owned();
    }
    if let Some(items) = field["anyOf"].as_array() {
        return items
            .iter()
            .map(schema_type)
            .collect::<Vec<_>>()
            .join(" | ");
    }
    if let Some(s) = field["$ref"].as_str() {
        return s.rsplit('/').next().unwrap_or(s).to_owned();
    }
    "any".to_owned()
}

fn mcp_method(tool: &Value, detail: bool) -> Result<Value> {
    let id = tool["name"].as_str().ok_or(INVALID)?;
    let hints = &tool["annotations"];
    let display = hints["title"]
        .as_str()
        .or_else(|| tool["title"].as_str())
        .unwrap_or(id);
    let description = tool["description"].as_str().unwrap_or(display);
    let effect = if id == "capture_game_screen" {
        "localWrite"
    } else if id == "analyze_screen" {
        "dynamic"
    } else if hints["destructiveHint"] == true {
        "destructive"
    } else if hints["readOnlyHint"] == true {
        "readOnly"
    } else {
        "mutating"
    };
    let callable = true;
    let schema = &tool["inputSchema"];
    let mut params = Vec::new();
    if let Some(properties) = schema["properties"].as_object() {
        for (name, field) in properties {
            let required = schema["required"]
                .as_array()
                .is_some_and(|fields| fields.iter().any(|key| key == name));
            params.push(json!({
                "name":name, "type":schema_type(field), "required":required,
                "description":field["description"].as_str().unwrap_or_default()
            }));
        }
    }
    let mut method = json!({
       "methodId":id,"displayName":display,"summary":summary(description),"group":"mcp","source":MCP_SOURCE,
       "effect":effect,"callable":callable,"parameters":params
    });
    method["executionMode"] = json!(if effect == "readOnly" {
        "api.read"
    } else {
        "api.invoke"
    });
    if detail {
        method["inputSchema"] = schema.clone();
        if let Some(output) = tool.get("outputSchema") {
            method["outputSchema"] = output.clone()
        }
        method["guide"] = guide(&method, MCP_SOURCE, callable);
    }
    Ok(method)
}

fn guide(method: &Value, source: &str, callable: bool) -> Value {
    let usage = if callable && method["effect"] == "readOnly" {
        "通过 api.read 读取完整宿主结果，凭据值按字段脱敏。"
    } else {
        "通过 api.invoke 调用当前宿主方法，必须携带 catalogVersion；写操作不自动重放。"
    };
    json!({
        "title":method["displayName"],"purpose":method["summary"],
        "whenToUse":[usage],"preconditions":["绝区零一条龙本机后端已启动并就绪。"],
        "sideEffects":[if callable{"仅读取当前服务的数据。"}else{"查看参数不会执行该方法。"}],
        "resultMeaning":if callable{"返回实际查询结果。"}else{"此处只展示宿主提供的方法签名。"},
        "verification":"再次查询可核对当前服务返回的内容。","rollback":"只读查询无需回滚。","examples":[],
        "documentationSource":"绝区零一条龙官方后端实时契约","sourceReference":source
    })
}

fn property(annotation: &str, param: &Value) -> Value {
    let mut field = json!({"x-python-annotation":annotation,"description":format!("宿主类型 {annotation}"),
        "x-json-serializable":param["json_serializable"],"x-coercible":param["coercible"]});
    let (base, nullable) = annotation
        .strip_suffix(" | None")
        .map_or((annotation, false), |s| (s, true));
    let ty = match base {
        "str" => "string",
        "int" => "integer",
        "float" => "number",
        "bool" => "boolean",
        s if s.starts_with("list[") => "array",
        _ => "",
    };
    if !ty.is_empty() {
        if nullable {
            field["anyOf"] = json!([{"type":ty},{"type":"null"}]);
        } else {
            field["type"] = json!(ty);
        }
    }
    if let Some(default) = param["default"].as_str() {
        field["x-python-default"] = json!(default);
        field["description"] = json!(format!("宿主类型 {annotation}，默认值 {default}"));
    }
    field
}

fn operation_method(op: &Value, source: &str) -> Result<Value> {
    let id = op["op_id"].as_str().ok_or(INVALID)?;
    let display = op["class_name"].as_str().ok_or(INVALID)?;
    let params = op["params"].as_array().ok_or(INVALID)?;
    let mut properties = json!({});
    let mut required = Vec::new();
    let mut parameters = Vec::new();
    for param in params {
        let name = param["name"].as_str().ok_or(INVALID)?;
        let ty = param["annotation"].as_str().ok_or(INVALID)?;
        let must = param["required"].as_bool().ok_or(INVALID)?;
        if must {
            required.push(name)
        }
        let field = property(ty, param);
        parameters.push(
            json!({"name":name,"type":ty,"required":must,"description":field["description"]}),
        );
        properties[name] = field;
    }
    let purpose = op["description"]
        .as_str()
        .map(summary)
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| {
            format!(
                "{} · {} 个参数",
                op["module"].as_str().unwrap_or(id),
                params.len()
            )
        });
    let mut method = json!({
        "methodId":id,"displayName":display,"summary":purpose,"group":"operation","source":source,
        "effect":"gameWrite","callable":true,"executionMode":"api.invoke","parameters":parameters
    });
    if source != OPS_SOURCE {
        method["inputSchema"] = json!({"type":"object","properties":properties,"required":required,"additionalProperties":false});
        method["guide"] = guide(&method, source, true);
    }
    Ok(method)
}

fn known_operation(ops: &[Value], id: &str) -> bool {
    id.len() <= 512
        && id.starts_with("zzz_od.")
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'.')
        && ops.iter().any(|op| op["op_id"] == id)
}

impl Backend {
    fn session(&self) -> Result<Session<'_>> {
        self.check()?;
        Session::open(&self.catalog)
    }

    pub fn methods(&self, args: Value) -> Result<Value> {
        let filter: Filter = serde_json::from_value(args).map_err(|_| "接口查询参数无效。")?;
        let limit = filter.limit.unwrap_or(20);
        if !matches!(filter.group.as_str(), "" | "mcp" | "operation")
            || filter.query.chars().count() > 128
            || !(1..=50).contains(&limit)
        {
            return Err("请检查分组、关键词或每页数量。");
        }
        let tools = self.session()?.tools()?;
        let ops = fetch_operations(self)?;
        let catalog_version = version(&tools, &ops)?;
        let mut methods = Vec::new();
        for item in &tools {
            methods.push(mcp_method(item, false)?)
        }
        for item in &ops {
            methods.push(operation_method(item, OPS_SOURCE)?)
        }
        for method in &mut methods {
            method["catalogVersion"] = json!(catalog_version);
        }
        let query = filter.query.trim().to_lowercase();
        methods.retain(|m| {
            query.is_empty()
                || ["methodId", "displayName", "summary"].iter().any(|key| {
                    m[*key]
                        .as_str()
                        .is_some_and(|s| s.to_lowercase().contains(&query))
                })
        });
        let count = methods.iter().filter(|m| m["group"] == "mcp").count();
        let groups =
            json!([{"id":"mcp","count":count},{"id":"operation","count":methods.len()-count}]);
        if !filter.group.is_empty() {
            methods.retain(|m| m["group"] == filter.group)
        }
        let total = methods.len();
        let offset = filter.offset.min(total);
        let end = (offset + limit).min(total);
        Ok(
            json!({"total":total,"items":&methods[offset..end],"offset":offset,"groups":groups,
            "catalogVersion":catalog_version,"nextOffset":(end<total).then_some(end)}),
        )
    }

    pub fn method(&self, args: Value) -> Result<Value> {
        let id = method_id(&args)?;
        let tools = self.session()?.tools()?;
        let ops = fetch_operations(self)?;
        let catalog_version = version(&tools, &ops)?;
        if id.starts_with("zzz_od.") {
            self.check()?;
            if !known_operation(&fetch_operations(self)?, id) {
                return Err(NO_METHOD);
            }
            let response = self
                .catalog
                .get("http://127.0.0.1:23001/game/operations/describe")
                .query("op_id", id)
                .header("Accept", "application/json")
                .call()
                .map_err(|_| OFFLINE)?;
            let op: Value = decode_http(response, 256 * 1024)?;
            if op["op_id"] != id {
                return Err(INVALID);
            }
            let mut method = operation_method(&op, DESC_SOURCE)?;
            method["catalogVersion"] = json!(catalog_version);
            return Ok(method);
        }
        let mut method = mcp_method(
            tools.iter().find(|t| t["name"] == id).ok_or(NO_METHOD)?,
            true,
        )?;
        method["catalogVersion"] = json!(catalog_version);
        Ok(method)
    }

    pub fn read(&self, args: Value) -> Result<Value> {
        self.invoke_api(args, false)
    }

    pub fn invoke(&self, args: Value) -> Result<Value> {
        self.invoke_api(args, true)
    }

    fn invoke_api(&self, args: Value, write: bool) -> Result<Value> {
        let req: Invocation = serde_json::from_value(args).map_err(|_| "查询参数无效。")?;
        let mut session = self.session()?;
        let tools = session.tools()?;
        let ops = fetch_operations(self)?;
        let catalog_version = version(&tools, &ops)?;
        if write && req.catalog_version.as_deref() != Some(catalog_version.as_str()) {
            return Err("目录版本缺失或已变化，请重新读取 api.describe 后提交。");
        }
        let mut arguments = req.arguments.unwrap_or_else(|| json!({}));
        if !arguments.is_object() {
            return Err("调用参数必须为对象。");
        }
        let tool_name = if req.method_id.starts_with("zzz_od.") {
            if !write {
                return Err(BLOCKED);
            }
            if !known_operation(&ops, &req.method_id) {
                return Err(NO_METHOD);
            }
            arguments = json!({"op_id":req.method_id,"args":arguments,"block":false});
            "run_operation"
        } else {
            req.method_id.as_str()
        };
        let tool = tools
            .iter()
            .find(|t| t["name"] == tool_name)
            .ok_or(NO_METHOD)?;
        if !write && !read_only(tool, &arguments) {
            return Err(BLOCKED);
        }
        let mut result = session.call(tool_name, arguments)?;
        redact(&mut result);
        let value = result.get("structuredContent").cloned().unwrap_or_else(|| {
            result["content"][0]["text"]
                .as_str()
                .map(|text| serde_json::from_str(text).unwrap_or_else(|_| json!(text)))
                .unwrap_or(Value::Null)
        });
        Ok(
            json!({"methodId":req.method_id,"source":MCP_CALL,"catalogVersion":catalog_version,"result":value,"toolResult":result,"upstreamIsError":result["isError"] == true}),
        )
    }
}
