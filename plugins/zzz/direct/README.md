# 一条龙本机服务兼容入口

正式插件由 provider/ 在 GUI 内动态挂接本体，此目录保留对既有本机服务的兼容查询和调用，不作为宿主能力边界。

api.search / api.describe 保留服务实时给出的完整契约，api.read 调用读取方法，api.invoke 按本次 catalogVersion 调用已登记方法或 operation。查询不再固定为四个方法，写操作不自动重放。正式组包统一使用主仓标准适配器清单。
