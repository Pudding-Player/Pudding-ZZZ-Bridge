// zzz_core.cpp - 绝区零一条龙原生反射桥核心（生产单元；纯逻辑在 zzz_pure）。
//
// 运行形态：本模块随 zzz_bridge.dll 注入用户自己启动的一条龙 GUI 进程，
// 只通过 GetProcAddress 解析已加载 CPython DLL 的 C API；不链接 Python SDK、
// 不创建 Python 进程、不执行任何 Python 源码字符串（无 PyRun/eval/exec）。
// 宿主读写通过 Qt 事件队列派发到 GUI 主线程闭包内完成；
// 闭包只对真实对象的固定白名单属性/方法做 PyObject_GetAttrString / PyObject_Call。
// 排队超时跳过、执行中超时如实报 unknown，绝不自动重试。
//
// 配置端只读 factory._config_cache[f"{instance_idx}_{group_id}"] 真实缓存，
// 只读入口不调用 get_config 懒创建；显式 config.load 通过官方工厂加载配置。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifdef GetObject
#undef GetObject
#endif

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "windowsapp.lib")

#include "zzz_bridge_abi.h"
#include "zzz_pure.hpp"
#include "generated/python_view.hpp"
#include "generated/python_runtime.hpp"
#include "control_ipc.hpp"
#include "generated/contracts.hpp"
#include "generated/mcp_http.hpp"

namespace {
constexpr const char* kBridgeName = "zzz-native-bridge";
constexpr const char* kBridgeVersion = pudding::disclosure::kMcpServerVersion;
constexpr DWORD kDispatchWaitMs = 15000;
constexpr DWORD kStopPollTotalMs = 2000;
constexpr int kPyEq = 2;  // Py_EQ
constexpr int kMaxConnections = 8;  // 并发连接线程上限，超过直接拒绝
std::atomic<uint64_t> g_sessionGeneration{1};
std::atomic<uint64_t> g_sessionNonce{0};
thread_local uint64_t g_requestGeneration = 0;

winrt::hstring Widen(const std::string& utf8) {
    return winrt::to_hstring(utf8);
}
}  // namespace

// CPython C API：只经函数指针使用；类型对象按数据符号取得，类型判断走
// PyObject_Type（new ref 即时释放），不按偏移硬读对象头。
// ----------------------------------------------------------------------

// 绑定集合与类型判断方式已在 CPython 3.11 / 3.12（普通 GIL、x64）官方 DLL
// 导出上核实；更早或 free-threaded 构建未核实，靠解析失败自然拒绝附着。
bool ResolvePythonApi(HMODULE pythonDll) {
    if (!pythonDll) return false;
    // 已附着进程的 C API 地址不变；重连时不能改写仍被回调使用的函数表。
    if (g_py.ok) return true;
    auto fn = [&](const char* name) { return ::GetProcAddress(pythonDll, name); };
    auto data = [&](const char* name) { return reinterpret_cast<PyObject*>(::GetProcAddress(pythonDll, name)); };
    PythonApi api;
#define ZZZ_BIND(field, name) \
    api.field = reinterpret_cast<decltype(api.field)>(fn(name)); \
    if (!api.field) return false
    ZZZ_BIND(Py_IsInitialized, "Py_IsInitialized");
    api.Py_IsFinalizing = reinterpret_cast<decltype(api.Py_IsFinalizing)>(fn("Py_IsFinalizing"));
    if (!api.Py_IsFinalizing) api.Py_IsFinalizing = reinterpret_cast<decltype(api.Py_IsFinalizing)>(fn("_Py_IsFinalizing"));
    ZZZ_BIND(Py_IncRef, "Py_IncRef");
    ZZZ_BIND(Py_DecRef, "Py_DecRef");
    ZZZ_BIND(PyGILState_Ensure, "PyGILState_Ensure");
    ZZZ_BIND(PyGILState_Release, "PyGILState_Release");
    api.Py_AddPendingCall = reinterpret_cast<decltype(api.Py_AddPendingCall)>(fn("Py_AddPendingCall"));
    if (!api.Py_AddPendingCall) {
        api.Py_AddPendingCall = reinterpret_cast<decltype(api.Py_AddPendingCall)>(fn("PyOS_AddPendingCall"));
    }
    if (!api.Py_AddPendingCall) return false;
    ZZZ_BIND(PyImport_ImportModule, "PyImport_ImportModule");
    ZZZ_BIND(PyImport_GetModuleDict, "PyImport_GetModuleDict");
    ZZZ_BIND(PyObject_GetAttrString, "PyObject_GetAttrString");
    ZZZ_BIND(PyObject_SetAttrString, "PyObject_SetAttrString");
    ZZZ_BIND(PyObject_GetItem, "PyObject_GetItem");
    ZZZ_BIND(PyObject_Call, "PyObject_Call");
    ZZZ_BIND(PyObject_CallObject, "PyObject_CallObject");
    ZZZ_BIND(PyObject_Str, "PyObject_Str");
    ZZZ_BIND(PyObject_Type, "PyObject_Type");
    ZZZ_BIND(PyObject_IsTrue, "PyObject_IsTrue");
    ZZZ_BIND(PyObject_RichCompareBool, "PyObject_RichCompareBool");
    ZZZ_BIND(PyErr_Occurred, "PyErr_Occurred");
    ZZZ_BIND(PyErr_Clear, "PyErr_Clear");
    ZZZ_BIND(PyUnicode_FromString, "PyUnicode_FromString");
    ZZZ_BIND(PyUnicode_AsUTF8, "PyUnicode_AsUTF8");
    ZZZ_BIND(PyUnicode_FromFormat, "PyUnicode_FromFormat");
    ZZZ_BIND(PyLong_FromLongLong, "PyLong_FromLongLong");
    ZZZ_BIND(PyLong_AsLongLong, "PyLong_AsLongLong");
    ZZZ_BIND(PyFloat_FromDouble, "PyFloat_FromDouble");
    ZZZ_BIND(PyFloat_AsDouble, "PyFloat_AsDouble");
    ZZZ_BIND(PyBool_FromLong, "PyBool_FromLong");
    ZZZ_BIND(PyDict_New, "PyDict_New");
    ZZZ_BIND(PyDict_SetItemString, "PyDict_SetItemString");
    ZZZ_BIND(PyDict_GetItemString, "PyDict_GetItemString");
    ZZZ_BIND(PyDict_GetItemWithError, "PyDict_GetItemWithError");
    ZZZ_BIND(PyDict_Copy, "PyDict_Copy");
    ZZZ_BIND(PyDict_Next, "PyDict_Next");
    ZZZ_BIND(PyList_Size, "PyList_Size");
    ZZZ_BIND(PyList_GetItem, "PyList_GetItem");
    ZZZ_BIND(PyList_New, "PyList_New");
    ZZZ_BIND(PyList_Append, "PyList_Append");
    ZZZ_BIND(PyDict_SetItem, "PyDict_SetItem");
    ZZZ_BIND(PyTuple_New, "PyTuple_New");
    ZZZ_BIND(PyTuple_SetItem, "PyTuple_SetItem");
    // Qt poster 需要的官方导出；缺失即解析失败、拒绝启动（fail closed）。
    ZZZ_BIND(PyCFunction_NewEx, "PyCFunction_NewEx");
    ZZZ_BIND(PyCapsule_New, "PyCapsule_New");
    ZZZ_BIND(PyCapsule_GetPointer, "PyCapsule_GetPointer");
#undef ZZZ_BIND
    api.pyLongType = data("PyLong_Type");
    api.pyFloatType = data("PyFloat_Type");
    api.pyUnicodeType = data("PyUnicode_Type");
    api.pyDictType = data("PyDict_Type");
    api.pyListType = data("PyList_Type");
    api.pyBoolType = data("PyBool_Type");
    api.pyNone = data("_Py_NoneStruct");
    if (!api.pyLongType || !api.pyFloatType || !api.pyUnicodeType || !api.pyDictType ||
        !api.pyListType || !api.pyBoolType || !api.pyNone) {
        return false;
    }
    api.ok = true;
    g_py = api;
    return true;
}

// 类型比较：PyObject_Type 返回 new ref，比较后立即释放，不读对象布局偏移。
bool TypeIs(PyObject* object, PyObject* expectedType) {
    if (!object || !expectedType) return false;
    PyObject* actual = g_py.PyObject_Type(object);
    if (!actual) {
        g_py.PyErr_Clear();
        return false;
    }
    bool same = actual == expectedType;
    g_py.Py_DecRef(actual);
    return same;
}

HMODULE FindLoadedPython() {
    const wchar_t* kNames[] = {
        L"python312.dll", L"python311.dll", L"python313.dll",
        L"python310.dll", L"python39.dll", L"python38.dll",
    };
    for (const wchar_t* name : kNames) {
        HMODULE module = ::GetModuleHandleW(name);
        if (module) return module;
    }
    return nullptr;
}

// ----------------------------------------------------------------------
// Qt 队列 poster：把主线程闭包经宿主已加载的 PySide6 调度到 Qt GUI 线程。
//
// Py_AddPendingCall 只在字节码边界执行；Qt GUI 长期停在 C++ 事件循环时
// pending call 可能一直等到用户活动，BGI 式空闲窗口无法保证响应。
// 改用官方 PySide6 QTimer.singleShot(0, context, functor) 重载：带 context
// 时可在任意线程安全调用，functor 在 context 所属的 GUI 线程、持有 GIL 时
// 执行。全程只用 CPython C API 反射已加载对象，不 import 业务模块、不执行
// 任何 Python 源码字符串、不链接 Qt SDK。
// ----------------------------------------------------------------------

// PyMethodDef 是 PyCFunction_NewEx 的文档化公共 ABI（name/meth/flags/doc
// 顺序自 CPython 1.x 起未变）；定义只使用公共前四字段，零初始化其余。
struct QtMethodDef {
    const char* ml_name;
    PyObject* (*ml_meth)(PyObject*, PyObject*);
    int ml_flags;
    const char* ml_doc;
};
constexpr int kMethNoargs = 0x0004;

// 一次投递：func（GUI 线程执行体）与 discard（丢弃回收钩子）只会经由
// consumed 原子标志二选一执行一次；call 本身只由 capsule 析构释放。
struct QtCall {
    std::atomic<bool> consumed{false};
    int (*func)(void*);
    void (*discard)(void*);
    void* arg;
};

struct QtPosterState {
    bool ready = false;              // 启动时一次性验证成功
    bool asyncio = false;
    PyObject* singleShot = nullptr;  // PySide6.QtCore.QTimer.singleShot（强引用）
    PyObject* context = nullptr;     // QApplication.instance() 现存实例（强引用）
};
QtPosterState g_qtPoster;

// capsule 析构（Qt context 销毁丢弃回调、或投递失败回收）：不执行工作
// （它应跑在 GUI 线程），经 discard 取消并释放 ticket，再释放 call。
void QtCapsuleDtor(PyObject* capsule) noexcept {
    void* pointer = g_py.PyCapsule_GetPointer(capsule, nullptr);
    if (!pointer) {
        g_py.PyErr_Clear();
        return;
    }
    auto* call = static_cast<QtCall*>(pointer);
    bool expected = false;
    if (call->consumed.compare_exchange_strong(expected, true)) {
        call->discard(call->arg);
    }
    delete call;
}

// PySide 调用的 native 回调：在 Qt GUI 线程、持有 GIL 时进入；
// noinline 防优化器把异常传播假设引入 C 边界。
PyObject* QtPosterCallback(PyObject* self, PyObject* /*args*/) noexcept {
    try {
        void* pointer = g_py.PyCapsule_GetPointer(self, nullptr);
        if (pointer) {
            auto* call = static_cast<QtCall*>(pointer);
            bool expected = false;
            if (call->consumed.compare_exchange_strong(expected, true)) {
                call->func(call->arg);  // HostJob::PyEntry 自身 noexcept + catch 全部
            }
        } else {
            g_py.PyErr_Clear();
        }
    } catch (...) {
        // 不越 C 边界；不自动任务。
    }
    g_py.Py_IncRef(g_py.pyNone);
    return g_py.pyNone;
}

// 静态方法定义：DLL 被 pin 至宿主退出，生命周期覆盖所有回调。
QtMethodDef g_qtPosterMethod = {"_zzz_bridge_dispatch", &QtPosterCallback, kMethNoargs, nullptr};

// 从已加载 sys.modules 解析 PySide6 QTimer.singleShot 与现存 QApplication
// 实例（只取 existing instance，绝不创建 App）。任何一环缺失都返回失败。
// 必须在持有 GIL 时调用。
bool EnsureQtPoster() {
    if (g_qtPoster.ready) return true;
    PyObject* modules = g_py.PyImport_GetModuleDict();
    if (!modules) return false;
    PyObject* qtCore = g_py.PyDict_GetItemString(modules, "PySide6.QtCore");  // borrowed
    if (!qtCore) return false;
    PyObject* timer = g_py.PyObject_GetAttrString(qtCore, "QTimer");
    if (!timer) {
        g_py.PyErr_Clear();
        return false;
    }
    PyObject* singleShot = g_py.PyObject_GetAttrString(timer, "singleShot");
    g_py.Py_DecRef(timer);
    if (!singleShot) {
        g_py.PyErr_Clear();
        return false;
    }
    PyObject* qtWidgets = g_py.PyDict_GetItemString(modules, "PySide6.QtWidgets");
    if (!qtWidgets) {
        g_py.Py_DecRef(singleShot);
        return false;
    }
    PyObject* appClass = g_py.PyObject_GetAttrString(qtWidgets, "QApplication");
    if (!appClass) {
        g_py.PyErr_Clear();
        g_py.Py_DecRef(singleShot);
        return false;
    }
    PyObject* instanceAttr = g_py.PyObject_GetAttrString(appClass, "instance");
    g_py.Py_DecRef(appClass);
    if (!instanceAttr) {
        g_py.PyErr_Clear();
        g_py.Py_DecRef(singleShot);
        return false;
    }
    PyObject* context = g_py.PyObject_CallObject(instanceAttr, nullptr);
    g_py.Py_DecRef(instanceAttr);
    if (!context) {
        g_py.PyErr_Clear();
        g_py.Py_DecRef(singleShot);
        return false;
    }
    if (context == g_py.pyNone) {
        // 无现存 GUI 实例（可能仍在启动或非 GUI 形态）：明确失败，不造假上下文。
        g_py.Py_DecRef(context);
        g_py.Py_DecRef(singleShot);
        return false;
    }
    g_qtPoster.singleShot = singleShot;
    g_qtPoster.context = context;
    g_qtPoster.ready = true;
    return true;
}

// 后台形态复用宿主主线程现存 asyncio 循环；不创建 QApplication、不启动解释器。
bool EnsureAsyncPoster() {
    auto modules=g_py.PyImport_GetModuleDict();if(!modules)return false;
    auto tasks=g_py.PyDict_GetItemString(modules,"asyncio.tasks"),threading=g_py.PyDict_GetItemString(modules,"threading");
    if(!tasks||!threading)return false;
    auto drop=[](PyObject* object){if(object)g_py.Py_DecRef(object);};using Ref=std::unique_ptr<PyObject,decltype(drop)>;
    auto own=[&](PyObject* object){return Ref(object,drop);};
    auto main=own(g_py.PyObject_GetAttrString(threading,"main_thread"));auto thread=own(main?g_py.PyObject_CallObject(main.get(),nullptr):nullptr);auto ident=own(thread?g_py.PyObject_GetAttrString(thread.get(),"ident"):nullptr);
    if(!ident){g_py.PyErr_Clear();return false;}auto mainId=g_py.PyLong_AsLongLong(ident.get());
    auto known=own(g_py.PyObject_GetAttrString(tasks,"_all_tasks"));
    auto sequence=reinterpret_cast<PyObject*(*)(PyObject*)>(GetProcAddress(FindLoadedPython(),"PySequence_List"));
    auto objects=own(known&&sequence?sequence(known.get()):nullptr);if(!objects){g_py.PyErr_Clear();return false;}
    for(intptr_t i=0;i<g_py.PyList_Size(objects.get());++i){auto task=g_py.PyList_GetItem(objects.get(),i);auto getter=own(g_py.PyObject_GetAttrString(task,"get_loop"));auto loop=own(getter?g_py.PyObject_CallObject(getter.get(),nullptr):nullptr);if(!loop){g_py.PyErr_Clear();continue;}
        auto id=own(g_py.PyObject_GetAttrString(loop.get(),"_thread_id"));if(!id||g_py.PyLong_AsLongLong(id.get())!=mainId){g_py.PyErr_Clear();continue;}
        auto running=own(g_py.PyObject_GetAttrString(loop.get(),"is_running"));auto ready=own(running?g_py.PyObject_CallObject(running.get(),nullptr):nullptr);if(!ready||g_py.PyObject_IsTrue(ready.get())!=1){g_py.PyErr_Clear();continue;}
        auto post=own(g_py.PyObject_GetAttrString(loop.get(),"call_soon_threadsafe"));if(!post){g_py.PyErr_Clear();continue;}
        g_qtPoster.singleShot=post.release();g_qtPoster.context=loop.release();g_qtPoster.asyncio=true;g_qtPoster.ready=true;return true;
    }return false;
}

// 生产投递入口：GIL 仅在创建与投递期间持有，等待回调期间已释放。
// 返回 0 = 已投递（所有权经 capsule 转移给 Qt 队列）；非 0 = 投递失败且
// arg 已释放（deadline 超限、poster 不可用、Qt 拒绝调用等，一律明确失败，
// 不降级 pending 路线）。
int ZzzPostViaQt(int (*func)(void*), void (*discard)(void*), void* arg, DWORD budgetMs) noexcept {
    DWORD started = ::GetTickCount();
    PyGilState gil = g_py.PyGILState_Ensure();  // 仅创建/投递期间持有
    int status = -1;
    bool ownershipTransferred = false;
    do {
        if (::GetTickCount() - started >= budgetMs) {
            // 拿 GIL 已耗尽请求预算：写操作不得再晚投递，如实失败。
            status = -2;
            break;
        }
        if (!g_qtPoster.ready) {
            status = -3;  // core 启动时已验证；运行中变 false 属不可能，fail closed
            break;
        }
        auto* call = new (std::nothrow) QtCall();
        if (!call) {
            status = -4;
            break;
        }
        call->func = func;
        call->discard = discard;
        call->arg = arg;
        // capsule 拥有 call；dtor 负责唯一释放（含 discard 路径）。
        // PyCapsule_New(pointer, name, destructor)。
        PyObject* capsule = g_py.PyCapsule_New(call, nullptr, &QtCapsuleDtor);
        if (!capsule) {
            g_py.PyErr_Clear();
            delete call;
            status = -5;
            break;
        }
        // METH_NOARGS 的 self 即 capsule；PyCFunction_NewEx 持有 capsule 强引用。
        PyObject* callback = g_py.PyCFunction_NewEx(&g_qtPosterMethod, capsule, nullptr);
        g_py.Py_DecRef(capsule);  // 释放本地引用，所有权交给 callback
        if (!callback) {
            g_py.PyErr_Clear();
            status = -5;  // capsule 引用归零已触发 dtor → discard(arg) 已释放
            ownershipTransferred = true;
            break;
        }
        PyObject* zero = g_qtPoster.asyncio ? nullptr : g_py.PyLong_FromLongLong(0);
        PyObject* args = (g_qtPoster.asyncio || zero) ? g_py.PyTuple_New(g_qtPoster.asyncio ? 1 : 3) : nullptr;
        if (!args) {
            if (zero) g_py.Py_DecRef(zero);
            g_py.PyErr_Clear();
            g_py.Py_DecRef(callback);  // → capsule dtor → discard(arg)
            status = -5;
            ownershipTransferred = true;
            break;
        }
        if(g_qtPoster.asyncio)g_py.PyTuple_SetItem(args,0,callback);
        else {
            g_py.PyTuple_SetItem(args, 0, zero);
            g_py.Py_IncRef(g_qtPoster.context);
            g_py.PyTuple_SetItem(args, 1, g_qtPoster.context);
            g_py.PyTuple_SetItem(args, 2, callback);
        }
        PyObject* result = g_py.PyObject_Call(g_qtPoster.singleShot, args, nullptr);
        g_py.Py_DecRef(args);
        if (!result) {
            g_py.PyErr_Clear();
            // args 释放时 callback/capsule 引用归零 → dtor → discard(arg)。
            status = -6;
            ownershipTransferred = true;
            break;
        }
        g_py.Py_DecRef(result);
        status = 0;
        ownershipTransferred = true;  // Qt 队列持有 callback（→capsule→call→arg）
    } while (false);
    g_py.PyGILState_Release(gil);
    if (!ownershipTransferred && status != 0) {
        discard(arg);  // 未进入 capsule 的失败分支：统一在此释放
    }
    return status;
}

// ----------------------------------------------------------------------
// HostReflector：白名单反射（只运行在主线程闭包内）
// ----------------------------------------------------------------------

// 仅在 GUI 线程且持有 GIL 时使用。借用引用在离开原容器前转为自有引用。
struct PyRelease {
    void operator()(PyObject* value) const { g_py.Py_DecRef(value); }
};
using PyRef = std::unique_ptr<PyObject, PyRelease>;

PyRef DictValue(PyObject* dict, const std::string& key) {
    if (!TypeIs(dict, g_py.pyDictType)) return {};
    PyObject* item = g_py.PyDict_GetItemString(dict, key.c_str());
    if (item) g_py.Py_IncRef(item);
    return PyRef(item);
}

struct AppEntry {
    std::string appId, appName;
    bool defaultGroup = false, internalApp = false, needNotify = false;
    bool supportsConfig = false;
};

struct InstanceEntry {
    long long idx = 0;
    std::string name;
    bool active = false;
};

struct CatalogData {
    std::vector<AppEntry> apps;  // 按 appId 排序
    std::vector<InstanceEntry> instances;
    std::string projectName;
    std::string groupAppId;
    std::string defaultGroupId;
    std::string instanceRun;
    JVar groupInstances{JVar::T::Arr};

    bool HasInstance(long long idx) const {
        return std::any_of(instances.begin(), instances.end(), [idx](const auto& i){ return i.idx == idx; });
    }

    void AppendScope(JVar& root) const {
        root.obj.emplace_back("currentInstanceIdx", JVar{JVar::T::Int, false, currentInstanceIdx});
        root.obj.emplace_back("defaultGroupId", JVar{JVar::T::Str, false, 0, 0, defaultGroupId});
        root.obj.emplace_back("groupAppId", JVar{JVar::T::Str, false, 0, 0, groupAppId});
        root.obj.emplace_back("instanceRun", JVar{JVar::T::Str, false, 0, 0, instanceRun});
        root.obj.emplace_back("groupInstanceIndices", groupInstances);
    }
    long long currentInstanceIdx = -1;
    uint64_t sessionNonce = 0;

    std::string Hash() const {
        JVar appsVar{JVar::T::Arr};
        for (const auto& app : this->apps) {
            JVar item{JVar::T::Obj};
            item.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, app.appId});
            item.obj.emplace_back("internalApp", JVar{JVar::T::Bool, app.internalApp});
            item.obj.emplace_back("defaultGroup", JVar{JVar::T::Bool, app.defaultGroup});
            item.obj.emplace_back("supportsConfig", JVar{JVar::T::Bool, app.supportsConfig});
            appsVar.arr.push_back(std::move(item));
        }
        JVar instancesVar{JVar::T::Arr};
        for (const auto& instance : this->instances) {
            JVar item{JVar::T::Obj};
            item.obj.emplace_back("idx", JVar{JVar::T::Int, false, instance.idx});
            item.obj.emplace_back("name", JVar{JVar::T::Str, false, 0, 0, instance.name});
            instancesVar.arr.push_back(std::move(item));
        }
        JVar root{JVar::T::Obj};
        root.obj.emplace_back("apps", std::move(appsVar));
        root.obj.emplace_back("instances", std::move(instancesVar));
        root.obj.emplace_back("project", JVar{JVar::T::Str, false, 0, 0, projectName});
        AppendScope(root);
        root.obj.emplace_back("bridgeSession", JVar{JVar::T::Str, false, 0, 0, std::to_string(sessionNonce)});
        return CanonicalHash(root);
    }
};

// 每次操作的堆上上下文：闭包与等待线程共享；排队/执行超时后闭包延迟
// 执行也只写这份共享存储，不会触碰已返回线程的栈。
struct OpContext {
    CatalogData catalog;
    std::string state;
    std::string currentApp;
    long long currentInstance = -1;
    std::string currentGroup;
    JVar lastRunResult{JVar::T::Null};
    bool hasLastRun = false;
    JVar lastAppResult{JVar::T::Null};
    bool ready = false;
    bool submitted = false;
    bool configFound = false;
    bool keyed = true;
    JVar configData{JVar::T::Null};
    std::string newConfigHash;
    std::vector<std::string> cachedGroups;
    std::string describeNote;
    JVar appInfo{JVar::T::Obj};
    JVar runRecord{JVar::T::Null};
};

struct HostReflector {
    PyObject* ctx = nullptr;  // 强引用缓存，找不到唯一实例前保持 null

    std::string Utf8Of(PyObject* value) {
        if (!value) return {};
        if (TypeIs(value, g_py.pyUnicodeType)) {
            const char* text = g_py.PyUnicode_AsUTF8(value);
            return text ? text : "";
        }
        PyObject* text = g_py.PyObject_Str(value);
        if (!text) {
            g_py.PyErr_Clear();
            return {};
        }
        const char* utf8 = g_py.PyUnicode_AsUTF8(text);
        std::string out = utf8 ? utf8 : "";
        g_py.Py_DecRef(text);
        return out;
    }

    PyObject* Attr(PyObject* object, const char* name) {
        PyObject* value = g_py.PyObject_GetAttrString(object, name);
        if (!value) g_py.PyErr_Clear();
        return value;  // new ref or null
    }

    PyRef Get(PyObject* object, const char* key) {
        return PyRef(object && object != g_py.pyNone ? Attr(object, key) : nullptr);
    }

    std::string Text(PyObject* object, const char* key) {
        auto value = Get(object, key);
        if (!value || value.get() == g_py.pyNone) return {};
        return Utf8Of(value.get());
    }

    long long Index(PyObject* object, const char* key) {
        auto value = Get(object, key);
        if (!TypeIs(value.get(), g_py.pyLongType)) return -1;
        auto idx = g_py.PyLong_AsLongLong(value.get());
        if (g_py.PyErr_Occurred()) { g_py.PyErr_Clear(); return -1; }
        return idx;
    }

    bool Flag(PyObject* object, const char* name) {
        auto value = Get(object, name);
        return TypeIs(value.get(), g_py.pyBoolType) && g_py.PyObject_IsTrue(value.get()) == 1;
    }

    std::string State(PyObject* run) {
        if (Flag(run, "is_context_stop")) return "stop";
        if (Flag(run, "is_context_pause")) return "pause";
        if (Flag(run, "is_context_running")) return "running";
        return "unknown";
    }

    // sys.modules['zzz_od.context.zzz_context'].ZContext + gc.get_objects() 找唯一实例。
    bool LocateContext(HostJob& job) {
        if (ctx) return true;
        PyObject* modules = g_py.PyImport_GetModuleDict();
        if (!modules) return job.Fail(503, "host_not_ready", "宿主 sys.modules 不可用");
        PyObject* module = g_py.PyDict_GetItemString(modules, "zzz_od.context.zzz_context");
        if (!module) {
            return job.Fail(503, "ctx_not_loaded", "宿主尚未加载 zzz_od.context.zzz_context 模块");
        }
        PyObject* zctxClass = Attr(module, "ZContext");
        if (!zctxClass) {
            return job.Fail(503, "host_incompatible", "ZContext 类不存在，宿主版本不受支持");
        }
        PyObject* gcModule = g_py.PyImport_ImportModule("gc");
        if (!gcModule) {
            g_py.Py_DecRef(zctxClass);
            g_py.PyErr_Clear();
            return job.Fail(503, "host_not_ready", "宿主 gc 模块不可用");
        }
        PyObject* getObjects = Attr(gcModule, "get_objects");
        g_py.Py_DecRef(gcModule);
        if (!getObjects) {
            g_py.Py_DecRef(zctxClass);
            return job.Fail(503, "host_incompatible", "gc.get_objects 不可用");
        }
        PyObject* objects = g_py.PyObject_CallObject(getObjects, nullptr);
        g_py.Py_DecRef(getObjects);
        if (!objects || !TypeIs(objects, g_py.pyListType)) {
            g_py.Py_DecRef(zctxClass);
            g_py.PyErr_Clear();
            return job.Fail(503, "host_not_ready", "gc.get_objects 未返回对象列表");
        }
        PyObject* found = nullptr;
        size_t count = 0;
        Py_ssize_t size = g_py.PyList_Size(objects);
        for (Py_ssize_t i = 0; i < size; ++i) {
            PyObject* item = g_py.PyList_GetItem(objects, i);  // borrowed
            if (item && TypeIs(item, zctxClass)) {
                if (++count == 1) {
                    g_py.Py_IncRef(item);
                    found = item;
                }
            }
        }
        g_py.Py_DecRef(objects);
        g_py.Py_DecRef(zctxClass);
        if (count == 0) return job.Fail(503, "ctx_not_found", "gc 中没有 ZContext 实例，等宿主完成启动后再试");
        if (count > 1) {
            g_py.Py_DecRef(found);
            return job.Fail(503, "ctx_ambiguous", "发现多个 ZContext 实例，拒绝猜测目标");
        }
        ctx = found;
        return true;
    }

    PyObject* RunContext(HostJob& job) {
        if (!LocateContext(job)) return nullptr;
        PyObject* run = Attr(ctx, "run_context");
        if (!run) {
            return job.Fail(503, "host_incompatible", "宿主缺少 run_context") ? nullptr : nullptr;
        }
        return run;
    }

    bool CollectCatalog(HostJob& job, CatalogData& out) {
        out.sessionNonce = g_sessionNonce.load();
        PyObject* run = RunContext(job);
        if (!run) return false;
        PyObject* factories = Attr(run, "_application_factory_map");
        g_py.Py_DecRef(run);
        if (!factories || !TypeIs(factories, g_py.pyDictType)) {
            if (factories) g_py.Py_DecRef(factories);
            return job.Fail(503, "host_not_ready", "宿主尚未完成应用注册");
        }
        Py_ssize_t pos = 0;
        PyObject* key = nullptr;
        PyObject* factory = nullptr;
        while (g_py.PyDict_Next(factories, &pos, &key, &factory)) {
            AppEntry entry;
            entry.appId = Utf8Of(key);
            PyObject* name = Attr(factory, "app_name");
            if (name) {
                entry.appName = Utf8Of(name);
                g_py.Py_DecRef(name);
            }
            if (entry.appName.empty()) entry.appName = entry.appId;
            entry.defaultGroup = Flag(factory, "default_group");
            auto internal = Get(factory, "internal_app");
            entry.internalApp = !TypeIs(internal.get(), g_py.pyBoolType) || g_py.PyObject_IsTrue(internal.get()) == 1;
            entry.needNotify = Flag(factory, "need_notify");
            entry.supportsConfig = SupportsConfig(factory);
            out.apps.push_back(std::move(entry));
        }
        g_py.Py_DecRef(factories);
        std::sort(out.apps.begin(), out.apps.end(),
                  [](const AppEntry& a, const AppEntry& b) { return a.appId < b.appId; });

        PyObject* oneDragon = Attr(ctx, "one_dragon_config");
        if (!oneDragon) return job.Fail(503, "host_incompatible", "宿主缺少 one_dragon_config");
        auto constants = DictValue(g_py.PyImport_GetModuleDict(), "one_dragon.base.operation.application.application_const");
        out.groupAppId = Text(constants.get(), "ONE_DRAGON_APP_ID");
        out.defaultGroupId = Text(constants.get(), "DEFAULT_GROUP_ID");
        out.instanceRun = Text(oneDragon, "instance_run");
        auto participating = Get(oneDragon, "instance_list_in_od");
        PyObject* instances = Attr(oneDragon, "instance_list");
        g_py.Py_DecRef(oneDragon);
        if (!instances || !TypeIs(instances, g_py.pyListType)) {
            if (instances) g_py.Py_DecRef(instances);
            return job.Fail(503, "host_incompatible", "宿主 instance_list 不可读");
        }
        Py_ssize_t count = g_py.PyList_Size(instances);
        for (Py_ssize_t i = 0; i < count; ++i) {
            PyObject* item = g_py.PyList_GetItem(instances, i);
            if (!item) continue;
            InstanceEntry entry;
            entry.idx = Index(item, "idx");
            if (entry.idx < 0 || out.HasInstance(entry.idx)) {
                g_py.Py_DecRef(instances);
                return job.Fail(409, "invalid_instance", "宿主的实例编号缺失或重复");
            }
            PyObject* name = Attr(item, "name");
            if (name) {
                entry.name = Utf8Of(name);
                g_py.Py_DecRef(name);
            }
            PyObject* active = Attr(item, "active");
            if (active) {
                entry.active = g_py.PyObject_IsTrue(active) == 1;
                g_py.Py_DecRef(active);
            }
            out.instances.push_back(std::move(entry));
        }
        g_py.Py_DecRef(instances);
        PyObject* projectConfig = Attr(ctx, "project_config");
        if (projectConfig) {
            PyObject* name = Attr(projectConfig, "project_name");
            if (name) {
                out.projectName = Utf8Of(name);
                g_py.Py_DecRef(name);
            }
            g_py.Py_DecRef(projectConfig);
        }
        if (out.projectName.empty()) out.projectName = "unknown";
        out.currentInstanceIdx = Index(ctx, "current_instance_idx");
        // 与 OneDragonApp.handle_init 对齐，读取实际参与实例（含临时选择），按起始实例轮转。
        auto configModule = DictValue(g_py.PyImport_GetModuleDict(), "one_dragon.base.config.one_dragon_config");
        auto modes = Get(configModule.get(), "InstanceRun");
        auto all = Get(modes.get(), "ALL");
        auto allItem = Get(all.get(), "value");
        auto allMode = Text(allItem.get(), "value");
        auto& sequence = out.groupInstances.arr;
        if (!out.instanceRun.empty() && !allMode.empty() && TypeIs(participating.get(), g_py.pyListType)) {
            if (out.instanceRun == allMode) {
                for (Py_ssize_t i = 0; i < g_py.PyList_Size(participating.get()); ++i) {
                    auto idx = Index(g_py.PyList_GetItem(participating.get(), i), "idx");
                    if (!out.HasInstance(idx)) return job.Fail(409, "unknown_instance", "一条龙实例列表已变化");
                    sequence.push_back(JVar{JVar::T::Int, false, idx});
                }
            }
            if (sequence.empty() && out.HasInstance(out.currentInstanceIdx)) {
                sequence.push_back(JVar{JVar::T::Int, false, out.currentInstanceIdx});
            }
            auto first = std::find_if(sequence.begin(), sequence.end(),
                [&](const auto& idx){ return idx.i == out.currentInstanceIdx; });
            if (first != sequence.end()) std::rotate(sequence.begin(), first, sequence.end());
        }
        return true;
    }

    // Python 值 → JVar；读方向最深 4 层，更深以占位呈现；未知类型只报类型名。
    bool VarFromPython(HostJob& job, PyObject* value, int depth, JVar& out) {
        if (!value) return job.Fail(500, "read_failed", "宿主返回空值");
        if (value == g_py.pyNone) {
            out = JVar{JVar::T::Null};
            return true;
        }
        if (TypeIs(value, g_py.pyBoolType)) {
            out = JVar{JVar::T::Bool, g_py.PyObject_IsTrue(value) == 1};
            return true;
        }
        if (TypeIs(value, g_py.pyLongType)) {
            long long number = g_py.PyLong_AsLongLong(value);
            if (number == -1 && g_py.PyErr_Occurred()) {
                g_py.PyErr_Clear();
                out = JVar{JVar::T::Str, false, 0, 0, Utf8Of(value)};  // 大整数不造假精度
                return true;
            }
            out = JVar{JVar::T::Int, false, number};
            return true;
        }
        if (TypeIs(value, g_py.pyFloatType)) {
            out = JVar{JVar::T::Real};
            out.d = g_py.PyFloat_AsDouble(value);
            return true;
        }
        if (TypeIs(value, g_py.pyUnicodeType)) {
            out = JVar{JVar::T::Str, false, 0, 0, Utf8Of(value)};
            return true;
        }
        if (depth >= 4) {
            out = JVar{JVar::T::Str, false, 0, 0, "[深层结构]"};
            return true;
        }
        if (TypeIs(value, g_py.pyListType)) {
            out = JVar{JVar::T::Arr};
            Py_ssize_t size = g_py.PyList_Size(value);
            for (Py_ssize_t i = 0; i < size; ++i) {
                JVar item;
                if (!VarFromPython(job, g_py.PyList_GetItem(value, i), depth + 1, item)) return false;
                out.arr.push_back(std::move(item));
            }
            return true;
        }
        if (TypeIs(value, g_py.pyDictType)) {
            out = JVar{JVar::T::Obj};
            Py_ssize_t pos = 0;
            PyObject* k = nullptr;
            PyObject* v = nullptr;
            while (g_py.PyDict_Next(value, &pos, &k, &v)) {
                JVar item;
                if (!VarFromPython(job, v, depth + 1, item)) return false;
                out.obj.emplace_back(Utf8Of(k), std::move(item));
            }
            return true;
        }
        // 未知类型只取类型名：PyObject_Type 是 new ref，用完即释放。
        PyObject* typeObject = g_py.PyObject_Type(value);
        if (!typeObject) {
            g_py.PyErr_Clear();
            out = JVar{JVar::T::Str, false, 0, 0, "<object>"};
            return true;
        }
        PyObject* typeName = Attr(typeObject, "__name__");
        std::string label = typeName ? Utf8Of(typeName) : "object";
        if (typeName) g_py.Py_DecRef(typeName);
        g_py.Py_DecRef(typeObject);
        out = JVar{JVar::T::Str, false, 0, 0, "<" + label + ">"};
        return true;
    }

    // JVar → PyObject（写方向值已按安全规则校验过）。
    PyObject* VarToPython(const JVar& value) {
        switch (value.t) {
            case JVar::T::Null: { PyObject* none = g_py.pyNone; g_py.Py_IncRef(none); return none; }
            case JVar::T::Bool: return g_py.PyBool_FromLong(value.b ? 1 : 0);
            case JVar::T::Int: return g_py.PyLong_FromLongLong(value.i);
            case JVar::T::Real: return g_py.PyFloat_FromDouble(value.d);
            case JVar::T::Str: return g_py.PyUnicode_FromString(value.s.c_str());
            case JVar::T::Arr: {
                PyObject* list = g_py.PyList_New(0);
                if (!list) return nullptr;
                for (const auto& item : value.arr) {
                    PyObject* element = VarToPython(item);
                    if (!element || g_py.PyList_Append(list, element) != 0) {
                        if (element) g_py.Py_DecRef(element);
                        g_py.Py_DecRef(list);
                        g_py.PyErr_Clear();
                        return nullptr;
                    }
                    g_py.Py_DecRef(element);
                }
                return list;
            }
            case JVar::T::Obj: {
                PyObject* dict = g_py.PyDict_New();
                if (!dict) return nullptr;
                for (const auto& kv : value.obj) {
                    PyObject* element = VarToPython(kv.second);
                    PyObject* keyObj = g_py.PyUnicode_FromString(kv.first.c_str());
                    if (!element || !keyObj || g_py.PyDict_SetItem(dict, keyObj, element) != 0) {
                        if (element) g_py.Py_DecRef(element);
                        if (keyObj) g_py.Py_DecRef(keyObj);
                        g_py.Py_DecRef(dict);
                        g_py.PyErr_Clear();
                        return nullptr;
                    }
                    g_py.Py_DecRef(element);
                    g_py.Py_DecRef(keyObj);
                }
                return dict;
            }
        }
        return nullptr;
    }

    // 比较真实工厂方法身份，不把抽象基类的抛错占位方法当成配置能力。
    bool SupportsConfig(PyObject* factory) {
        auto module = DictValue(g_py.PyImport_GetModuleDict(), "one_dragon.base.operation.application.application_factory");
        auto base = Get(module.get(), "ApplicationFactory");
        auto placeholder = Get(base.get(), "create_config");
        auto bound = Get(factory, "create_config");
        auto implementation = Get(bound.get(), "__func__");
        return implementation && placeholder && implementation.get() != placeholder.get();
    }

    // 只读真实缓存 factory._config_cache[f"{instance_idx}_{group_id}"]；
    PyObject* CachedConfig(HostJob& job, const std::string& appId, long long instanceIdx,
                           const std::string& groupId, bool load = false) {
        PyRef run(RunContext(job));
        if (!run) return nullptr;
        auto factories = Get(run.get(), "_application_factory_map");
        auto factory = DictValue(factories.get(), appId);
        if (!factory) {
            job.Fail(404, "app_not_found", "应用未注册：" + appId);
            return nullptr;
        }
        auto cache = Get(factory.get(), "_config_cache");
        if (!TypeIs(cache.get(), g_py.pyDictType)) {
            job.Fail(503, "host_incompatible", "当前版本没有可读取的应用配置缓存");
            return nullptr;
        }
        auto config = DictValue(cache.get(), std::to_string(instanceIdx) + "_" + groupId);
        if (!config && load && SupportsConfig(factory.get())) {
            if (State(run.get()) != "stop") {
                job.Fail(409, "host_busy", "请在宿主空闲时加载应用配置，未启动任务。");
                return nullptr;
            }
            auto getter = Get(factory.get(), "get_config");
            PyRef args(g_py.PyTuple_New(2));
            if (!getter || !args) {
                job.Fail(503, "host_incompatible", "宿主缺少配置加载方法");
                return nullptr;
            }
            auto index = g_py.PyLong_FromLongLong(instanceIdx);
            auto group = g_py.PyUnicode_FromString(groupId.c_str());
            if (!index || !group) {
                if (index) g_py.Py_DecRef(index);
                if (group) g_py.Py_DecRef(group);
                g_py.PyErr_Clear();
                job.Fail(500, "config_load_failed", "无法构造配置加载参数，未启动任务。");
                return nullptr;
            }
            g_py.PyTuple_SetItem(args.get(), 0, index);
            g_py.PyTuple_SetItem(args.get(), 1, group);
            config.reset(g_py.PyObject_CallObject(getter.get(), args.get()));
            if (!config || config.get() == g_py.pyNone) {
                g_py.PyErr_Clear();
                job.Fail(422, "config_unavailable", "宿主工厂未返回应用配置，未启动任务。");
                return nullptr;
            }
        }
        if (!config) {
            job.Fail(422, "config_not_cached", "请先用 config.load 加载所选实例和分组的应用配置。共享设置通过 runtime 目录查询。");
            return nullptr;
        }
        return config.release();
    }

    // 工厂缓存由实例和组共同定位，不能把另一账号的缓存列为当前账号可用。
    void CollectCachedGroups(PyObject* factory, long long idx, std::vector<std::string>& groups) {
        const auto prefix = std::to_string(idx) + "_";
        PyObject* cache = Attr(factory, "_config_cache");
        if (!cache || !TypeIs(cache, g_py.pyDictType)) {
            if (cache) g_py.Py_DecRef(cache);
            return;
        }
        Py_ssize_t pos = 0;
        PyObject* k = nullptr;
        PyObject* v = nullptr;
        while (g_py.PyDict_Next(cache, &pos, &k, &v)) {
            std::string key = Utf8Of(k);
            if (key.starts_with(prefix) && key.size() > prefix.size()) {
                std::string group = key.substr(prefix.size());
                if (std::find(groups.begin(), groups.end(), group) == groups.end()) {
                    groups.push_back(group);
                }
            }
        }
        g_py.Py_DecRef(cache);
        std::sort(groups.begin(), groups.end());
    }

    // 只返回宿主声明的结果字段。OperationResult.data 可含任意对象，不能直接展开。
    JVar Snapshot(PyObject* obj, std::initializer_list<std::pair<const char*, const char*>> fields) {
        if (!obj || obj == g_py.pyNone) return {};
        JVar result{JVar::T::Obj};
        for (const auto& [name, attr] : fields) {
            auto value = Get(obj, attr);
            JVar item;
            if (TypeIs(value.get(), g_py.pyBoolType))
                item = JVar{JVar::T::Bool, g_py.PyObject_IsTrue(value.get()) == 1};
            else if (TypeIs(value.get(), g_py.pyLongType)) {
                auto number = g_py.PyLong_AsLongLong(value.get());
                if (g_py.PyErr_Occurred()) g_py.PyErr_Clear();
                else item = JVar{JVar::T::Int, false, number};
            } else if (TypeIs(value.get(), g_py.pyUnicodeType)) {
                item = JVar{JVar::T::Str, false, 0, 0, Utf8Of(value.get())};
            } else if (value && value.get() != g_py.pyNone) {
                auto literal = Get(value.get(), "value");
                if (TypeIs(literal.get(), g_py.pyUnicodeType))
                    item = JVar{JVar::T::Str, false, 0, 0, Utf8Of(literal.get())};
            }
            result.obj.emplace_back(name, std::move(item));
        }
        return result;
    }

    // 组合配置没有唯一可写的根。仅描述宿主已加载的 YAML 分区及字段类型，
    // 不调用业务 getter、不合并样例和用户配置，也不将分区当作可写字段。
    JVar ConfigSections(PyObject* config) {
        JVar sections{JVar::T::Arr};
        auto attrs = Get(config, "__dict__");
        if (!TypeIs(attrs.get(), g_py.pyDictType)) return sections;
        Py_ssize_t pos = 0;
        PyObject *name = nullptr, *child = nullptr;
        while (g_py.PyDict_Next(attrs.get(), &pos, &name, &child)) {
            if (!TypeIs(name, g_py.pyUnicodeType)) continue;
            auto key = Utf8Of(name);
            if (key.empty() || key[0] == '_' || IsSensitiveKey(key) || IsForbiddenWriteKey(key)) continue;
            PyRef type(g_py.PyObject_Type(child));
            if (!type || Text(type.get(), "__module__") != "one_dragon.base.config.yaml_config" ||
                Text(type.get(), "__name__") != "YamlConfig") continue;
            auto storage = Get(child, "__dict__");
            auto values = DictValue(storage.get(), "data");
            if (!TypeIs(values.get(), g_py.pyDictType)) continue;
            JVar section{JVar::T::Obj};
            section.obj.emplace_back("name", JVar{JVar::T::Str, false, 0, 0, key});
            JVar fields{JVar::T::Arr};
            Py_ssize_t p = 0;
            PyObject *k = nullptr, *v = nullptr;
            while (g_py.PyDict_Next(values.get(), &p, &k, &v)) {
                if (!TypeIs(k, g_py.pyUnicodeType)) continue;
                auto field = Utf8Of(k);
                if (IsSensitiveKey(field) || IsForbiddenWriteKey(field)) continue;
                JVar info{JVar::T::Obj};
                info.obj.emplace_back("key", JVar{JVar::T::Str, false, 0, 0, field});
                PyRef valueType(g_py.PyObject_Type(v));
                info.obj.emplace_back("type", JVar{JVar::T::Str, false, 0, 0, Text(valueType.get(), "__name__")});
                fields.arr.push_back(std::move(info));
            }
            section.obj.emplace_back("fields", std::move(fields));
            sections.arr.push_back(std::move(section));
        }
        return sections;
    }

    void ReleaseContext() {
        if (!ctx) return;
        if (g_py.Py_IsInitialized && (!g_py.Py_IsFinalizing || g_py.Py_IsFinalizing() == 0)) {
            PyGilState state = g_py.PyGILState_Ensure();
            g_py.Py_DecRef(ctx);
            g_py.PyGILState_Release(state);
        }
        ctx = nullptr;
    }
};

// ----------------------------------------------------------------------
// 桥状态、请求 JSON 解析与工具路由
// ----------------------------------------------------------------------

// 桥运行状态：无 joinable 线程成员（工作线程全部 detach），停止只翻转
// 标志并关监听，不在 DllMain 或 GIL 边界做任何 join。
struct BridgeState {
    std::mutex authMutex;
    uint16_t port = ZZZ_BRIDGE_DEFAULT_PORT;
    std::string token;
    std::atomic<bool> running{false};
    std::atomic<int> activeConnections{0};
    JobHub jobs;
    HostReflector host;
    SOCKET listenSocket = INVALID_SOCKET;

    // 防护与鉴权复用纯逻辑单元的 VerifyHttpRequest。
    const char* VerifyRequest(const HttpRequest& request) {
        std::lock_guard<std::mutex> lock(authMutex);
        return VerifyHttpRequest(request, port, token);
    }
};

BridgeState g_state;

JobHub::Result DispatchHost(std::function<bool(HostJob&)> work, DWORD waitMs) {
    const uint64_t generation = g_requestGeneration ? g_requestGeneration : g_sessionGeneration.load();
    return g_state.jobs.Dispatch(
        [generation, work = std::move(work)](HostJob& job) {
            if (!g_state.running.load() || generation != g_sessionGeneration.load()) {
                return job.Fail(409, "bridge_session_changed", "桥会话已变化，本次未执行，请重新读取状态");
            }
            return work(job);
        }, waitMs);
}

struct ToolResponse {
    int status = 200;
    std::string json;
};

// ServeConnection 在定义之前使用；桥停止绝不结束宿主进程。
uint32_t StopBridgeCore();

bool ParseBodyObject(const std::string& body, JVar& out, ToolResponse& response) {
    if (body.empty()) {
        out = JVar{JVar::T::Obj};
        return true;
    }
    try {
        namespace W = winrt::Windows::Data::Json;
        W::JsonValue parsed = W::JsonValue::Parse(Widen(body));
        JVar value;
        if (!JsonToJVar(parsed, value) || value.t != JVar::T::Obj) {
            response.status = 400;
            response.json = ErrorJson("bad_json", "请求体必须是 JSON 对象");
            return false;
        }
        out = std::move(value);
        return true;
    } catch (...) {
        response.status = 400;
        response.json = ErrorJson("bad_json", "请求体不是合法 JSON");
        return false;
    }
}

const JVar* FindField(const JVar& object, const std::string& key) {
    for (const auto& kv : object.obj) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

bool FieldString(const JVar& object, const std::string& key, std::string& out) {
    const JVar* field = FindField(object, key);
    if (!field || field->t != JVar::T::Str) return false;
    out = field->s;
    return true;
}

bool FieldInteger(const JVar& object, const std::string& key, long long& out) {
    const JVar* field = FindField(object, key);
    if (!field || field->t != JVar::T::Int) return false;
    out = field->i;
    return true;
}

// 主线程闭包错误 → HTTP 响应。
void ApplyDispatchFailure(const JobHub::Result& result, ToolResponse& response) {
    if (result.outcome == DispatchOutcome::Executed && !result.ok) {
        response.status = result.failStatus;
        response.json = ErrorJson(result.failCode, result.failMessage);
        return;
    }
    if (result.outcome == DispatchOutcome::QueueTimeout) {
        response.status = 503;
        response.json = ErrorJson("host_busy", "宿主主线程未处理排队请求，本次已跳过，请稍后重试");
        return;
    }
    if (result.outcome == DispatchOutcome::RunTimeout) {
        response.status = 504;
        response.json = ErrorJson("dispatch_timeout", "宿主主线程执行超时，结果未知；不会自动重试");
        return;
    }
    response.status = 503;
    response.json = ErrorJson("queue_full",
                              "未能投递到宿主执行队列（无可用 PySide6 调度上下文、队列已满或已超请求期限），"
                              "本次未执行，请稍后重试");
}

void AppendVerification(JVar& target, bool verified, const char* scope) {
    JVar verification{JVar::T::Obj};
    verification.obj.emplace_back("status", JVar{JVar::T::Str, false, 0, 0, verified ? "succeeded" : "unknown"});
    verification.obj.emplace_back("scope", JVar{JVar::T::Str, false, 0, 0, scope});
    target.obj.emplace_back("verification", std::move(verification));
}

// 读取运行状态的小闭包（复用于 status / api.read / 轮询）。
JobHub::Result DispatchStatusProbe(std::shared_ptr<OpContext> data, bool withCatalog) {
    return DispatchHost(
        [data, withCatalog](HostJob& job) {
            HostReflector& host = g_state.host;
            PyObject* run = host.RunContext(job);
            if (!run) return false;
            PyRef owner(run);
            data->state = host.State(run);
            data->currentApp = host.Text(run, "current_app_id");
            data->currentGroup = host.Text(run, "current_group_id");
            data->currentInstance = host.Index(run, "current_instance_idx");
            auto lastRun = host.Get(run, "last_run_result");
            data->lastRunResult = host.Snapshot(lastRun.get(), {
                {"finishReason", "finish_reason"}, {"appId", "app_id"},
                {"instanceIdx", "instance_idx"}, {"groupId", "group_id"}});
            data->hasLastRun = data->lastRunResult.t != JVar::T::Null;
            auto lastApp = host.Get(run, "last_application_result");
            data->lastAppResult = host.Snapshot(lastApp.get(), {{"success", "success"}, {"status", "status"}});
            data->ready = host.Flag(host.ctx, "ready_for_application");
            if (!withCatalog) data->catalog.currentInstanceIdx = host.Index(host.ctx, "current_instance_idx");
            if (withCatalog && !host.CollectCatalog(job, data->catalog)) return false;
            return true;
        },
        kDispatchWaitMs);
}

void ToolStatus(const JVar& /*body*/, ToolResponse& response) {
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchStatusProbe(data, true);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    JVar host{JVar::T::Obj};
    host.obj.emplace_back("projectName", JVar{JVar::T::Str, false, 0, 0, data->catalog.projectName});
    host.obj.emplace_back("attached", JVar{JVar::T::Bool, true});
    host.obj.emplace_back("readyForApplication", JVar{JVar::T::Bool, data->ready});
    host.obj.emplace_back("contextState", JVar{JVar::T::Str, false, 0, 0, data->state});
    JVar current{JVar::T::Obj};
    current.obj.emplace_back("appId",
                             data->currentApp.empty() ? JVar{JVar::T::Null}
                                                      : JVar{JVar::T::Str, false, 0, 0, data->currentApp});
    current.obj.emplace_back("instanceIdx",
                             data->currentInstance < 0 ? JVar{JVar::T::Null}
                                                       : JVar{JVar::T::Int, false, data->currentInstance});
    current.obj.emplace_back("currentGroup",
                             data->currentGroup.empty() ? JVar{JVar::T::Null}
                                                        : JVar{JVar::T::Str, false, 0, 0, data->currentGroup});
    host.obj.emplace_back("current", std::move(current));
    host.obj.emplace_back("lastRunResult",
                          data->hasLastRun ? data->lastRunResult : JVar{JVar::T::Null});
    JVar instances{JVar::T::Arr};
    for (const auto& instance : data->catalog.instances) {
        JVar item{JVar::T::Obj};
        item.obj.emplace_back("idx", JVar{JVar::T::Int, false, instance.idx});
        item.obj.emplace_back("name", JVar{JVar::T::Str, false, 0, 0, instance.name});
        item.obj.emplace_back("active", JVar{JVar::T::Bool, instance.active});
        instances.arr.push_back(std::move(item));
    }
    host.obj.emplace_back("instances", std::move(instances));
    data->catalog.AppendScope(host);
    host.obj.emplace_back("lastApplicationResult", data->lastAppResult);
    // 宿主代码版本需要执行 git 命令，桥不代取；以目录 hash 代替。
    host.obj.emplace_back("hostVersion", JVar{JVar::T::Null});
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("bridge", JVar{JVar::T::Str, false, 0, 0, kBridgeName});
    root.obj.emplace_back("bridgeVersion", JVar{JVar::T::Str, false, 0, 0, kBridgeVersion});
    root.obj.emplace_back("policyRevision", JVar{JVar::T::Str, false, 0, 0, "2026-12-15.3"});
    root.obj.emplace_back("nativeImage", JVar{JVar::T::Str, false, 0, 0, winrt::to_string(winrt::hstring(ZzzImageTag()))});
    root.obj.emplace_back("host", std::move(host));
    root.obj.emplace_back("catalogHash",
                          JVar{JVar::T::Str, false, 0, 0, data->catalog.Hash()});
    root.obj.emplace_back("appCount", JVar{JVar::T::Int, false, (long long)data->catalog.apps.size()});
    response.json = SerializeJVar(root);
}

void ToolCatalogSearch(const JVar& body, ToolResponse& response) {
    std::string query;
    bool includeInternal = false;
    FieldString(body, "query", query);
    if (const JVar* flag = FindField(body, "includeInternal")) {
        includeInternal = flag->t == JVar::T::Bool && flag->b;
    }
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchHost(
        [data](HostJob& job) { return g_state.host.CollectCatalog(job, data->catalog); },
        kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    JVar apps{JVar::T::Arr};
    size_t total = 0;
    std::string needle;
    for (char c : query) needle.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (const auto& app : data->catalog.apps) {
        bool groupEntry = app.appId == data->catalog.groupAppId;
        if (app.internalApp && !includeInternal && !groupEntry) continue;
        if (!needle.empty()) {
            std::string haystack = app.appId + "\n" + app.appName;
            for (char& c : haystack) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (haystack.find(needle) == std::string::npos) continue;
        }
        ++total;
        JVar item{JVar::T::Obj};
        item.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, app.appId});
        item.obj.emplace_back("appName", JVar{JVar::T::Str, false, 0, 0, app.appName});
        item.obj.emplace_back("defaultGroup", JVar{JVar::T::Bool, app.defaultGroup});
        item.obj.emplace_back("internalApp", JVar{JVar::T::Bool, app.internalApp});
        item.obj.emplace_back("needNotify", JVar{JVar::T::Bool, app.needNotify});
        item.obj.emplace_back("supportsConfig", JVar{JVar::T::Bool, app.supportsConfig});
        item.obj.emplace_back("runMethod", groupEntry ? JVar{JVar::T::Str, false, 0, 0, "runGroup"} :
                              app.internalApp ? JVar{} : JVar{JVar::T::Str, false, 0, 0, "run"});
        apps.arr.push_back(std::move(item));
    }
    JVar instances{JVar::T::Arr};
    for (const auto& instance : data->catalog.instances) {
        JVar item{JVar::T::Obj};
        item.obj.emplace_back("idx", JVar{JVar::T::Int, false, instance.idx});
        item.obj.emplace_back("name", JVar{JVar::T::Str, false, 0, 0, instance.name});
        item.obj.emplace_back("active", JVar{JVar::T::Bool, instance.active});
        instances.arr.push_back(std::move(item));
    }
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("apps", std::move(apps));
    root.obj.emplace_back("total", JVar{JVar::T::Int, false, (long long)total});
    root.obj.emplace_back("catalogHash", JVar{JVar::T::Str, false, 0, 0, data->catalog.Hash()});
    root.obj.emplace_back("instances", std::move(instances));
    data->catalog.AppendScope(root);
    response.json = SerializeJVar(root);
}

// 只读工厂已经加载的记录，避免为查询创建配置文件。日期和状态属于上次记录，
// 日常和周常的重置由各应用决定，不能从历史成功推断今日已经完成。
JVar CachedRecord(PyObject* factory, long long idx) {
    auto& host = g_state.host;
    auto records = host.Get(factory, "_run_record_cache");
    auto record = DictValue(records.get(), std::to_string(idx));
    return host.Snapshot(record.get(), {{"status","run_status"}, {"date","dt"}, {"time","run_time"},
                                       {"period","record_period"}, {"refreshHourOffset","game_refresh_hour_offset"}});
}

void ToolCatalogDescribe(const JVar& body, ToolResponse& response) {
    std::string appId;
    if (!FieldString(body, "appId", appId) || !IsValidAppId(appId)) {
        response.status = 400;
        response.json = ErrorJson("app_id_required", "describe 必须携带合法 appId");
        return;
    }
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchHost(
        [data, appId, body](HostJob& job) {
            HostReflector& host = g_state.host;
            if (!host.CollectCatalog(job, data->catalog)) return false;
            const AppEntry* entry = nullptr;
            for (const auto& app : data->catalog.apps) {
                if (app.appId == appId) entry = &app;
            }
            if (!entry) return job.Fail(404, "app_not_found", "应用未注册：" + appId);
            auto idx = data->catalog.currentInstanceIdx;
            if ((FindField(body, "instanceIdx") && !FieldInteger(body, "instanceIdx", idx)) ||
                !data->catalog.HasInstance(idx)) return job.Fail(422, "unknown_instance", "请选择目录中的实例");
            std::string group;
            if (FindField(body, "groupId") && (!FieldString(body, "groupId", group) || !IsValidGroupId(group)))
                return job.Fail(422, "bad_group_id", "请使用目录中的配置组标识");
            auto run = host.Get(host.ctx, "run_context");
            auto factories = host.Get(run.get(), "_application_factory_map");
            auto factory = DictValue(factories.get(), appId);
            if (!factory) return job.Fail(404, "app_not_found", "应用未注册：" + appId);
            auto attrs = host.Get(host.ctx, "__dict__");
            auto manager = DictValue(attrs.get(), "factory_manager");
            auto infos = host.Get(manager.get(), "_plugin_infos");
            auto info = DictValue(infos.get(), appId);
            data->appInfo = host.Snapshot(info.get(), {{"source","source"}, {"version","version"},
                {"factoryModule","factory_module"}, {"constModule","const_module"}});
            std::string source, module;
            if (FieldString(data->appInfo, "source", source) && source == "builtin" &&
                FieldString(data->appInfo, "factoryModule", module) && module.starts_with("zzz_od.") &&
                module.find("..") == std::string::npos &&
                std::all_of(module.begin(), module.end(), [](unsigned char c){
                    return std::isalnum(c) || c == '_' || c == '.';
                })) {
                std::replace(module.begin(), module.end(), '.', '/');
                data->appInfo.obj.emplace_back("sourcePath", JVar{JVar::T::Str, false, 0, 0, "src/" + module + ".py"});
            }
            data->runRecord = CachedRecord(factory.get(), idx);
            host.CollectCachedGroups(factory.get(), idx, data->cachedGroups);
            if (group.empty()) {
                group = data->catalog.defaultGroupId;
                const auto& cached = data->cachedGroups;
                if (!cached.empty() && std::find(cached.begin(), cached.end(), group) == cached.end())
                    group = cached.front();
            }
            data->currentInstance = idx;
            data->currentGroup = group;
            auto cache = host.Get(factory.get(), "_config_cache");
            auto config = DictValue(cache.get(), std::to_string(idx) + "_" + group);
            if (!config) {
                data->describeNote = "所选实例和分组尚未加载这项应用的配置。";
                return true;
            }
            auto values = host.Get(config.get(), "data");
            data->keyed = TypeIs(values.get(), g_py.pyDictType);
            if (!data->keyed) data->configData = host.ConfigSections(config.get());
            if (data->keyed && !host.VarFromPython(job, values.get(), 0, data->configData)) return false;
            data->configFound = true;
            return true;
        },
        kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    const AppEntry* entry = nullptr;
    for (const auto& app : data->catalog.apps) {
        if (app.appId == appId) entry = &app;
    }
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, entry->appId});
    root.obj.emplace_back("appName", JVar{JVar::T::Str, false, 0, 0, entry->appName});
    root.obj.emplace_back("defaultGroup", JVar{JVar::T::Bool, entry->defaultGroup});
    root.obj.emplace_back("internalApp", JVar{JVar::T::Bool, entry->internalApp});
    root.obj.emplace_back("needNotify", JVar{JVar::T::Bool, entry->needNotify});
    root.obj.emplace_back("catalogHash", JVar{JVar::T::Str, false, 0, 0, data->catalog.Hash()});
    root.obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, data->currentInstance});
    root.obj.emplace_back("groupId", JVar{JVar::T::Str, false, 0, 0, data->currentGroup});
    root.obj.emplace_back("application", std::move(data->appInfo));
    root.obj.emplace_back("cachedRunRecord", std::move(data->runRecord));
    root.obj.emplace_back("runMethod", entry->appId == data->catalog.groupAppId ?
        JVar{JVar::T::Str, false, 0, 0, "runGroup"} : entry->internalApp ?
        JVar{} : JVar{JVar::T::Str, false, 0, 0, "run"});
    JVar groups{JVar::T::Arr};
    for (const auto& group : data->cachedGroups) {
        groups.arr.emplace_back(JVar{JVar::T::Str, false, 0, 0, group});
    }
    root.obj.emplace_back("cachedGroups", std::move(groups));
    if (data->configFound && data->keyed) {
        JVar fields{JVar::T::Arr};
        std::vector<std::pair<std::string, JVar>> sorted(data->configData.obj);
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& kv : sorted) {
            JVar item{JVar::T::Obj};
            item.obj.emplace_back("key", JVar{JVar::T::Str, false, 0, 0, kv.first});
            item.obj.emplace_back("valueType", JVar{JVar::T::Str, false, 0, 0, TypeNameOf(kv.second)});
            item.obj.emplace_back("sensitive", JVar{JVar::T::Bool, IsSensitiveKey(kv.first)});
            std::string reason;
            bool writable = !entry->internalApp && !IsSensitiveKey(kv.first) &&
                            !IsForbiddenWriteKey(kv.first) && IsSafeWriteValue(kv.second, 0, reason);
            item.obj.emplace_back("writable", JVar{JVar::T::Bool, writable});
            fields.arr.push_back(std::move(item));
        }
        root.obj.emplace_back("configFields", std::move(fields));
    } else if (!data->keyed) {
        root.obj.emplace_back("configSections", std::move(data->configData));
        root.obj.emplace_back("configWritable", JVar{JVar::T::Bool, false});
    } else {
        root.obj.emplace_back("configUnavailable", JVar{JVar::T::Str, false, 0, 0, data->describeNote});
    }
    response.json = SerializeJVar(root);
}

void ToolApiRead(const JVar& body, ToolResponse& response) {
    const JVar* fields = FindField(body, "fields");
    if (!fields || fields->t != JVar::T::Arr || fields->arr.empty() || fields->arr.size() > 16) {
        response.status = 400;
        response.json = ErrorJson("fields_required", "api.read 必须携带 1-16 个 fields");
        return;
    }
    static const char* kAllowed[] = {
        "context.state", "context.current", "context.lastRunResult",
        "context.lastApplicationResult", "context.ready", "instance.currentIdx",
    };
    for (const auto& field : fields->arr) {
        if (field.t != JVar::T::Str) {
            response.status = 422;
            response.json = ErrorJson("field_not_allowed", "fields 只允许字符串白名单");
            return;
        }
        bool known = false;
        for (const char* allowed : kAllowed) {
            if (field.s == allowed) known = true;
        }
        if (!known) {
            response.status = 422;
            response.json = ErrorJson("field_not_allowed", "不允许读取的字段：" + field.s);
            return;
        }
    }
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchStatusProbe(data, false);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    JVar values{JVar::T::Obj};
    for (const auto& field : fields->arr) {
        if (field.s == "context.state") {
            values.obj.emplace_back(field.s, JVar{JVar::T::Str, false, 0, 0, data->state});
        } else if (field.s == "context.ready") {
            values.obj.emplace_back(field.s, JVar{JVar::T::Bool, data->ready});
        } else if (field.s == "instance.currentIdx") {
            auto idx = data->catalog.currentInstanceIdx;
            values.obj.emplace_back(field.s, idx < 0 ? JVar{} : JVar{JVar::T::Int, false, idx});
        } else if (field.s == "context.lastRunResult") {
            values.obj.emplace_back(field.s, data->lastRunResult);
        } else if (field.s == "context.lastApplicationResult") {
            values.obj.emplace_back(field.s, data->lastAppResult);
        } else {  // context.current
            JVar current{JVar::T::Obj};
            current.obj.emplace_back(
                "appId", data->currentApp.empty() ? JVar{JVar::T::Null}
                                                  : JVar{JVar::T::Str, false, 0, 0, data->currentApp});
            current.obj.emplace_back(
                "instanceIdx", data->currentInstance < 0 ? JVar{JVar::T::Null}
                                                         : JVar{JVar::T::Int, false, data->currentInstance});
            current.obj.emplace_back(
                "groupId", data->currentGroup.empty() ? JVar{JVar::T::Null}
                                                      : JVar{JVar::T::Str, false, 0, 0, data->currentGroup});
            values.obj.emplace_back(field.s, std::move(current));
        }
    }
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("values", std::move(values));
    response.json = SerializeJVar(root);
}

// 校验 catalogHash 并取回目录数据；失败时已写响应。
bool CheckCatalogHash(const JVar& body, CatalogData& catalog, ToolResponse& response) {
    std::string expected;
    if (!FieldString(body, "catalogHash", expected)) {
        response.status = 400;
        response.json = ErrorJson("catalog_hash_required", "本操作必须携带 status 或目录工具返回的 catalogHash");
        return false;
    }
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchHost(
        [data](HostJob& job) { return g_state.host.CollectCatalog(job, data->catalog); },
        kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return false;
    }
    std::string actual = data->catalog.Hash();
    if (actual.empty() || !SecureTokenEqual(expected, actual)) {
        response.status = 409;
        response.json = ErrorJson("catalog_hash_mismatch", "宿主应用目录已变化，请重新获取目录后再操作");
        return false;
    }
    catalog = std::move(data->catalog);
    return true;
}

// 版本凭据在 GUI 队列实际执行时再核对，避免排队期间切账号后误操作。
bool RecheckCatalog(HostJob& job, const std::string& expected) {
    CatalogData actual;
    if (!g_state.host.CollectCatalog(job, actual)) return false;
    if (expected.empty() || !SecureTokenEqual(expected, actual.Hash()))
        return job.Fail(409, "catalog_hash_mismatch", "应用或实例范围已变化，请重新读取目录");
    return true;
}

void ToolApiInvoke(const JVar& body, ToolResponse& response) {
    CatalogData catalog;
    if (!CheckCatalogHash(body, catalog, response)) return;
    std::string method;
    if (!FieldString(body, "method", method)) {
        response.status = 400;
        response.json = ErrorJson("bad_method", "请选择 run、runGroup、pause、resume 或 stop");
        return;
    }
    if (method != "run" && body.obj.size() != 2) {
        response.status = 400;
        response.json = ErrorJson("bad_arguments", "该操作只接受 method 和 catalogHash");
        return;
    }
    if (method == "pause" || method == "resume") {
        auto state = std::make_shared<std::string>();
        const std::string wanted = method == "pause" ? "pause" : "running";
        auto control = DispatchHost([state, wanted, hash = catalog.Hash()](HostJob& job) {
            if (!RecheckCatalog(job, hash)) return false;
            auto& host = g_state.host;
            auto run = host.Get(host.ctx, "run_context");
            const auto before = host.State(run.get());
            if (before != "running" && before != "pause")
                return job.Fail(409, "no_active_run", "没有可暂停或继续的运行任务");
            // 宿主只提供切换方法。已在目标状态时不调用，避免把重复请求执行成反向操作。
            if (before != wanted) {
                auto toggle = host.Get(run.get(), "switch_context_pause_and_run");
                if (!toggle) return job.Fail(503, "host_incompatible", "当前版本没有暂停或继续入口");
                PyRef result(g_py.PyObject_CallObject(toggle.get(), nullptr));
                if (!result) {
                    g_py.PyErr_Clear();
                    return job.Fail(500, "outcome_unknown", "状态切换结果未知，请先核对当前任务");
                }
            }
            *state = host.State(run.get());
            return true;
        }, kDispatchWaitMs);
        if (control.outcome != DispatchOutcome::Executed || !control.ok) {
            ApplyDispatchFailure(control, response);
            return;
        }
        JVar root{JVar::T::Obj};
        root.obj.emplace_back("contextState", JVar{JVar::T::Str, false, 0, 0, *state});
        root.obj.emplace_back("verified", JVar{JVar::T::Bool, *state == wanted});
        AppendVerification(root, *state == wanted, method.c_str());
        if (*state != wanted) response.status = 409;
        response.json = SerializeJVar(root);
        return;
    }
    if (method == "stop") {
        // stop_running 返回的是逻辑停止（状态机收口），不代表工作线程已结束；
        // 确认窗口内未观察到停止则如实返回 unknown。
        JobHub::Result stopResult = DispatchHost(
            [hash = catalog.Hash()](HostJob& job) {
                if (!RecheckCatalog(job, hash)) return false;
                PyObject* run = g_state.host.RunContext(job);
                if (!run) return false;
                if (g_state.host.State(run) == "stop") {
                    g_py.Py_DecRef(run);
                    return true;
                }
                PyObject* stop = g_state.host.Attr(run, "stop_running");
                g_py.Py_DecRef(run);
                if (!stop) return job.Fail(503, "host_incompatible", "宿主缺少 stop_running");
                PyObject* result = g_py.PyObject_CallObject(stop, nullptr);
                g_py.Py_DecRef(stop);
                if (!result) {
                    g_py.PyErr_Clear();
                    return job.Fail(500, "invoke_failed", "stop_running 调用失败");
                }
                g_py.Py_DecRef(result);
                return true;
            },
            kDispatchWaitMs);
        if (stopResult.outcome != DispatchOutcome::Executed || !stopResult.ok) {
            ApplyDispatchFailure(stopResult, response);
            return;
        }
        DWORD deadline = ::GetTickCount() + kStopPollTotalMs;
        std::string stopStatus = "unknown";
        while (::GetTickCount() < deadline) {
            ::Sleep(50);
            auto probe = std::make_shared<OpContext>();
            JobHub::Result state = DispatchStatusProbe(probe, false);
            if (state.outcome == DispatchOutcome::Executed && state.ok) {
                if (probe->state == "stop") {
                    stopStatus = "stopped";
                    break;
                }
            } else if (state.outcome == DispatchOutcome::QueueTimeout ||
                       state.outcome == DispatchOutcome::RunTimeout) {
                break;  // 主线程忙/执行中卡住：不重试，保持 unknown
            }
        }
        auto final = std::make_shared<OpContext>();
        JobHub::Result finalProbe = DispatchStatusProbe(final, false);
        JVar root{JVar::T::Obj};
        root.obj.emplace_back("stopStatus", JVar{JVar::T::Str, false, 0, 0, stopStatus});
        if (finalProbe.outcome == DispatchOutcome::Executed && finalProbe.ok) {
            root.obj.emplace_back("contextState", JVar{JVar::T::Str, false, 0, 0, final->state});
            root.obj.emplace_back("lastRunResult",
                                  final->hasLastRun ? final->lastRunResult : JVar{JVar::T::Null});
        } else {
            root.obj.emplace_back("contextState", JVar{JVar::T::Str, false, 0, 0, "unknown"});
            root.obj.emplace_back("lastRunResult", JVar{JVar::T::Null});
        }
        root.obj.emplace_back(
            "note",
            JVar{JVar::T::Str, false, 0, 0,
                 stopStatus == "stopped"
                     ? "已确认宿主运行状态机进入停止"
                     : "停止请求已发出，但确认窗口内未观察到停止（stop_running 只代表逻辑停止）；状态未知，稍后用 api.read 复核"});
        response.json = SerializeJVar(root);
        return;
    }
    const bool groupRun = method == "runGroup";
    if (!groupRun && method != "run") {
        response.status = 400;
        response.json = ErrorJson("bad_method", "请选择 run、runGroup、pause、resume 或 stop");
        return;
    }
    std::string appId, groupId;
    long long instanceIdx = -1;
    if (groupRun) {
        // 组合由宿主的公开常量指定，调用方不能提供内部应用标识或替换实例范围。
        appId = catalog.groupAppId;
        instanceIdx = catalog.currentInstanceIdx;
        if (catalog.groupInstances.arr.empty() || !IsValidGroupId(catalog.defaultGroupId)) {
            response.status = 409;
            response.json = ErrorJson("missing_scope", "无法确认一条龙已配置的实例范围");
            return;
        }
    } else if (!FieldString(body, "appId", appId) || !FieldInteger(body, "instanceIdx", instanceIdx)) {
        response.status = 400;
        response.json = ErrorJson("run_target_required", "run 必须携带 appId 与整型 instanceIdx");
        return;
    }
    if (!IsValidAppId(appId)) {
        response.status = 422;
        response.json = ErrorJson("bad_app_id", "appId 含非法字符");
        return;
    }
    if (const JVar* group = FindField(body, "groupId")) {
        if (group->t != JVar::T::Str || !IsValidGroupId(group->s)) {
            response.status = 422;
            response.json = ErrorJson("bad_group_id", "groupId 含非法字符");
            return;
        }
        groupId = group->s;
    } else {
        groupId = catalog.defaultGroupId;
    }
    if (!IsValidGroupId(groupId) || instanceIdx != catalog.currentInstanceIdx) {
        response.status = 409;
        response.json = ErrorJson("invalid_run_target", "独立应用沿用当前实例，请核对实例和配置组");
        return;
    }
    const AppEntry* entry = nullptr;
    for (const auto& app : catalog.apps) {
        if (app.appId == appId) entry = &app;
    }
    if (!entry) {
        response.status = 404;
        response.json = ErrorJson("app_not_found", "应用未注册：" + appId);
        return;
    }
    if (!groupRun && (entry->internalApp || appId == catalog.groupAppId)) {
        response.status = 422;
        response.json = ErrorJson("internal_app_forbidden", "此应用不能单独运行");
        return;
    }
    if (!catalog.HasInstance(instanceIdx)) {
        response.status = 422;
        response.json = ErrorJson("unknown_instance", "实例不存在，请以目录实例列表为准");
        return;
    }
    // run_application_async(app_id=..., instance_idx=..., group_id=...)：
    // 真实方法返回 bool 只表示是否提交线程池，不代表执行完成。
    auto runData = std::make_shared<OpContext>();
    JobHub::Result runResult = DispatchHost(
        [runData, appId, instanceIdx, groupId, hash = catalog.Hash(),
         defaultGroup = catalog.defaultGroupId](HostJob& job) {
            if (!RecheckCatalog(job, hash)) return false;
            HostReflector& host = g_state.host;
            if (!host.Flag(host.ctx, "ready_for_application"))
                return job.Fail(409, "host_not_ready", "一条龙还在初始化，本次未提交应用");
            PyObject* run = host.RunContext(job);
            if (!run) return false;
            bool stopping = false;
            PyObject* stopFlag = host.Attr(run, "is_context_stop");
            if (stopFlag) {
                stopping = g_py.PyObject_IsTrue(stopFlag) == 1;
                g_py.Py_DecRef(stopFlag);
            }
            auto current = host.Get(run, "current_application");
            if (!stopping || !current || current.get() != g_py.pyNone) {
                g_py.Py_DecRef(run);
                return job.Fail(409, "already_running", "已有任务在运行或收尾，本次未提交应用");
            }
            if (groupId != defaultGroup) {
                auto factories = host.Get(run, "_application_factory_map");
                auto factory = DictValue(factories.get(), appId);
                auto cache = host.Get(factory.get(), "_config_cache");
                if (!DictValue(cache.get(), std::to_string(instanceIdx) + "_" + groupId)) {
                    g_py.Py_DecRef(run);
                    return job.Fail(422, "unknown_group", "请选择当前实例已加载的配置组");
                }
            }
            auto submit = host.Get(run, "run_application_async");
            g_py.Py_DecRef(run);
            if (!submit) return job.Fail(503, "host_incompatible", "宿主缺少应用提交入口");
            PyRef args(g_py.PyTuple_New(0));
            PyRef kwargs(g_py.PyDict_New());
            auto setItem = [&](const char* name, PyObject* value) {
                PyRef owned(value);
                return value && g_py.PyDict_SetItemString(kwargs.get(), name, value) == 0;
            };
            if (!args || !kwargs || !setItem("app_id", g_py.PyUnicode_FromString(appId.c_str())) ||
                !setItem("instance_idx", g_py.PyLong_FromLongLong(instanceIdx)) ||
                !setItem("group_id", g_py.PyUnicode_FromString(groupId.c_str()))) {
                g_py.PyErr_Clear();
                return job.Fail(500, "invoke_failed", "构造调用参数失败");
            }
            PyRef submitted(g_py.PyObject_Call(submit.get(), args.get(), kwargs.get()));
            if (!TypeIs(submitted.get(), g_py.pyBoolType)) {
                g_py.PyErr_Clear();
                return job.Fail(500, "outcome_unknown", "宿主未确认是否已提交，请先核对当前任务");
            }
            runData->submitted = g_py.PyObject_IsTrue(submitted.get()) == 1;
            return true;
        },
        kDispatchWaitMs);
    if (runResult.outcome != DispatchOutcome::Executed || !runResult.ok) {
        ApplyDispatchFailure(runResult, response);
        return;
    }
    if (!runData->submitted) {
        JVar root{JVar::T::Obj};
        root.obj.emplace_back("accepted", JVar{JVar::T::Bool, false});
        root.obj.emplace_back("submissionStatus", JVar{JVar::T::Str, false, 0, 0, "notSubmitted"});
        JVar error{JVar::T::Obj};
        error.obj.emplace_back("code", JVar{JVar::T::Str, false, 0, 0, "submission_rejected"});
        error.obj.emplace_back("message", JVar{JVar::T::Str, false, 0, 0, "宿主拒绝提交，本次未启动应用"});
        root.obj.emplace_back("error", std::move(error));
        root.obj.emplace_back(
            "reason",
            JVar{JVar::T::Str, false, 0, 0, "宿主拒绝提交（可能刚好有其他任务启动），请稍后用 api.read 核对状态"});
        response.status = 409;
        response.json = SerializeJVar(root);
        return;
    }
    auto probe = std::make_shared<OpContext>();
    JobHub::Result state = DispatchStatusProbe(probe, false);
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("accepted", JVar{JVar::T::Bool, true});
    if (groupRun) root.obj.emplace_back("groupInstanceIndices", catalog.groupInstances);
    JVar verification{JVar::T::Obj};
    verification.obj.emplace_back("status", JVar{JVar::T::Str, false, 0, 0, "succeeded"});
    const bool sameInstance = groupRun ? std::any_of(catalog.groupInstances.arr.begin(), catalog.groupInstances.arr.end(),
        [&](const auto& item) { return item.i == probe->currentInstance; }) : probe->currentInstance == instanceIdx;
    const bool sameApplication = probe->currentApp == appId || (groupRun && probe->currentGroup == groupId &&
        std::any_of(catalog.apps.begin(), catalog.apps.end(), [&](const auto& app) { return app.appId == probe->currentApp && app.defaultGroup && !app.internalApp; }));
    const bool launched = state.outcome == DispatchOutcome::Executed && state.ok && probe->state == "running" && sameInstance && sameApplication;
    verification.obj.emplace_back("scope", JVar{JVar::T::Str, false, 0, 0, launched ? "launch" : "submission"});
    root.obj.emplace_back("verification", std::move(verification));
    root.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, appId});
    root.obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, instanceIdx});
    root.obj.emplace_back("groupId", JVar{JVar::T::Str, false, 0, 0, groupId});
    root.obj.emplace_back(
        "contextState",
        JVar{JVar::T::Str, false, 0, 0,
             state.outcome == DispatchOutcome::Executed && state.ok ? probe->state : "unknown"});
    root.obj.emplace_back(
        "note",
        JVar{JVar::T::Str, false, 0, 0,
             "已提交运行请求（submitted），不代表执行完成；用 api.read 跟进 context.state 与 context.lastRunResult"});
    response.json = SerializeJVar(root);
}

// app_group_manager.get_group_config 会迁移旧配置。读操作仅观察 GUI 已加载的分组。
bool GroupItems(HostJob& job, PyObject* group, const CatalogData& catalog, JVar& items) {
    auto& host = g_state.host;
    auto apps = host.Get(group, "app_list");
    if (!TypeIs(apps.get(), g_py.pyListType))
        return job.Fail(503, "host_incompatible", "宿主的应用组列表不可读");
    items = JVar{JVar::T::Arr};
    for (Py_ssize_t i = 0; i < g_py.PyList_Size(apps.get()); ++i) {
        auto app = g_py.PyList_GetItem(apps.get(), i);
        auto id = host.Text(app, "app_id");
        auto registered = std::find_if(catalog.apps.begin(), catalog.apps.end(),
            [&](const auto& a){ return a.appId == id && !a.internalApp && a.defaultGroup; });
        auto enabled = host.Get(app, "enabled");
        if (registered == catalog.apps.end() || !TypeIs(enabled.get(), g_py.pyBoolType) || !IsValidAppId(id))
            return job.Fail(409, "invalid_group", "应用组与当前目录不一致，请刷新宿主应用列表");
        JVar item{JVar::T::Obj};
        item.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, id});
        item.obj.emplace_back("appName", JVar{JVar::T::Str, false, 0, 0, registered->appName});
        item.obj.emplace_back("enabled", JVar{JVar::T::Bool, g_py.PyObject_IsTrue(enabled.get()) == 1});
        item.obj.emplace_back("persisted", JVar{JVar::T::Bool, host.Flag(app, "is_persisted")});
        items.arr.push_back(std::move(item));
    }
    return true;
}

bool ChangeGroup(HostJob& job, PyObject* group, const JVar& body, const CatalogData& catalog, JVar& items) {
    auto& host = g_state.host;
    auto run = host.Get(host.ctx, "run_context");
    auto current = host.Get(run.get(), "current_application");
    if (host.State(run.get()) != "stop" || !current || current.get() != g_py.pyNone)
        return job.Fail(409, "already_running", "有应用在运行或收尾，本次未调整应用组");
    auto order = FindField(body, "order");
    auto enabled = FindField(body, "enabled");
    std::string appId;
    auto expected = items;
    if (order) {
        if (body.obj.size() != 4 || order->t != JVar::T::Arr || order->arr.empty() ||
            order->arr.size() > 512 || order->arr.size() != items.arr.size())
            return job.Fail(422, "invalid_order", "请提交完整的应用顺序");
        auto remaining = items.arr;
        expected.arr.clear();
        for (const auto& id : order->arr) {
            auto found = std::find_if(remaining.begin(), remaining.end(), [&](const auto& item){
                return id.t == JVar::T::Str && FindField(item, "appId")->s == id.s;
            });
            if (found == remaining.end())
                return job.Fail(422, "invalid_order", "顺序中包含重复或不存在的应用");
            expected.arr.push_back(*found);
            remaining.erase(found);
        }
        for (auto& item : expected.arr)
            for (auto& [key, value] : item.obj)
                if (key == "persisted") value.b = true;
    } else {
        if (body.obj.size() != 5 || !FieldString(body, "appId", appId) ||
            !enabled || enabled->t != JVar::T::Bool)
            return job.Fail(422, "invalid_selection", "请指定应用及其启用状态");
        auto item = std::find_if(expected.arr.begin(), expected.arr.end(), [&](const auto& value){
            return FindField(value, "appId")->s == appId;
        });
        if (item == expected.arr.end())
            return job.Fail(422, "not_in_group", "应用不在当前应用组中");
        for (auto& [key, value] : item->obj) {
            if (key == "enabled") value.b = enabled->b;
            if (key == "persisted" && enabled->b) value.b = true;
        }
    }

    auto setter = host.Get(group, order ? "set_app_order" : "set_app_enable");
    PyRef args(g_py.PyTuple_New(order ? 1 : 2));
    PyObject* target = order ? host.VarToPython(*order) : g_py.PyUnicode_FromString(appId.c_str());
    PyRef first(target);
    PyRef second(order ? nullptr : host.VarToPython(*enabled));
    if (!setter || !args || !first || (!order && !second)) {
        g_py.PyErr_Clear();
        return job.Fail(503, "host_incompatible", "当前宿主不能调整此应用组");
    }
    g_py.PyTuple_SetItem(args.get(), 0, first.release());
    if (!order) g_py.PyTuple_SetItem(args.get(), 1, second.release());
    PyRef changed(g_py.PyObject_CallObject(setter.get(), args.get()));
    if (!changed) {
        g_py.PyErr_Clear();
        return job.Fail(500, "outcome_unknown", "宿主未确认应用组修改，请先重新读取");
    }
    if (!GroupItems(job, group, catalog, items)) return false;
    if (SerializeJVar(items) != SerializeJVar(expected))
        return job.Fail(409, "verification_failed", "应用组回读与请求不一致，请重新核对");
    return true;
}

// 两个视图共用同一次目录快照。预览遵从宿主的轮换顺序，记录列表可查看任意登记实例。
void ToolRecords(const JVar& body, bool preview, ToolResponse& response) {
    long long offset = 0, limit = 30;
    if ((FindField(body, "offset") && !FieldInteger(body, "offset", offset)) ||
        (FindField(body, "limit") && !FieldInteger(body, "limit", limit)) ||
        offset < 0 || offset > 100000 || limit < 1 || limit > 60 ||
        (preview && (FindField(body, "instanceIdx") || FindField(body, "appId")))) {
        response.status = 400;
        response.json = ErrorJson("invalid_page", "请检查分页参数，组合预览的实例范围由宿主确定");
        return;
    }
    auto root = std::make_shared<JVar>(JVar{JVar::T::Obj});
    auto result = DispatchHost([root, body, preview, offset, limit](HostJob& job) {
        auto& host = g_state.host;
        CatalogData catalog;
        if (!host.CollectCatalog(job, catalog)) return false;
        auto run = host.Get(host.ctx, "run_context");
        auto factories = host.Get(run.get(), "_application_factory_map");
        if (!factories) return job.Fail(503, "unavailable", "应用工厂尚未加载");
        catalog.AppendScope(*root);
        root->obj.emplace_back("catalogHash", JVar{JVar::T::Str, false, 0, 0, catalog.Hash()});
        JVar rows{JVar::T::Arr}, missing{JVar::T::Arr};
        long long total = 0;
        auto append = [&](long long idx, const std::string& id, JVar item) {
            if (total++ < offset || static_cast<long long>(rows.arr.size()) >= limit) return;
            auto factory = DictValue(factories.get(), id);
            auto record = CachedRecord(factory.get(), idx);
            item.obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, idx});
            item.obj.emplace_back("recordLoaded", JVar{JVar::T::Bool, record.t == JVar::T::Obj});
            item.obj.emplace_back("record", std::move(record));
            rows.arr.push_back(std::move(item));
        };
        if (preview) {
            if (!IsValidGroupId(catalog.defaultGroupId) || catalog.groupInstances.arr.empty())
                return job.Fail(409, "group_unavailable", "尚未取得一条龙实例范围");
            auto manager = host.Get(host.ctx, "app_group_manager");
            auto cache = host.Get(manager.get(), "_config_cache");
            for (const auto& instance : catalog.groupInstances.arr) {
                auto group = DictValue(cache.get(), std::to_string(instance.i) + "_" + catalog.defaultGroupId);
                if (!group) {
                    missing.arr.push_back(instance);
                    continue;
                }
                JVar items;
                if (!GroupItems(job, group.get(), catalog, items)) return false;
                for (auto& item : items.arr) {
                    if (!FindField(item, "enabled")->b) continue;
                    auto id = FindField(item, "appId")->s;
                    append(instance.i, id, std::move(item));
                }
            }
            root->obj.emplace_back("complete", JVar{JVar::T::Bool, missing.arr.empty()});
            root->obj.emplace_back("unloadedInstances", std::move(missing));
        } else {
            auto idx = catalog.currentInstanceIdx;
            if ((FindField(body, "instanceIdx") && !FieldInteger(body, "instanceIdx", idx)) ||
                !catalog.HasInstance(idx)) return job.Fail(422, "unknown_instance", "请选择已登记的实例");
            std::string target;
            if (FindField(body, "appId") && (!FieldString(body, "appId", target) || !IsValidAppId(target)))
                return job.Fail(400, "bad_app_id", "请使用完整应用标识");
            for (const auto& app : catalog.apps) {
                if (!target.empty() && app.appId != target) continue;
                JVar item{JVar::T::Obj};
                item.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, app.appId});
                item.obj.emplace_back("appName", JVar{JVar::T::Str, false, 0, 0, app.appName});
                append(idx, app.appId, std::move(item));
            }
            if (!target.empty() && !total) return job.Fail(404, "app_not_found", "当前实例没有登记该应用");
        }
        root->obj.emplace_back("total", JVar{JVar::T::Int, false, total});
        root->obj.emplace_back("hasMore", JVar{JVar::T::Bool, offset + limit < total});
        root->obj.emplace_back("items", std::move(rows));
        return true;
    }, kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    response.json = SerializeJVar(*root);
}

void ToolGroup(const JVar& body, bool update, ToolResponse& response) {
    auto root = std::make_shared<JVar>(JVar{JVar::T::Obj});
    auto result = DispatchHost([root, body, update](HostJob& job) {
        auto& host = g_state.host;
        CatalogData catalog;
        if (!host.CollectCatalog(job, catalog)) return false;
        auto idx = catalog.currentInstanceIdx;
        if (((update || FindField(body, "instanceIdx")) && !FieldInteger(body, "instanceIdx", idx)) ||
            !catalog.HasInstance(idx)) return job.Fail(422, "unknown_instance", "请选择目录中的实例");
        if (!IsValidGroupId(catalog.defaultGroupId))
            return job.Fail(503, "group_unavailable", "宿主尚未声明默认应用组");
        auto manager = host.Get(host.ctx, "app_group_manager");
        auto cache = host.Get(manager.get(), "_config_cache");
        auto group = DictValue(cache.get(), std::to_string(idx) + "_" + catalog.defaultGroupId);
        auto catalogHash = catalog.Hash();
        catalog.AppendScope(*root);
        root->obj.emplace_back("catalogHash", JVar{JVar::T::Str, false, 0, 0, catalogHash});
        root->obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, idx});
        root->obj.emplace_back("loaded", JVar{JVar::T::Bool, bool(group)});
        if (!group) {
            if (update) return job.Fail(409, "group_not_loaded", "所选实例尚未加载一条龙应用组");
            return true;
        }
        JVar items;
        if (!GroupItems(job, group.get(), catalog, items)) return false;
        auto revision = [&] {
            JVar snapshot = *root;
            snapshot.obj.emplace_back("items", items);
            return CanonicalHash(snapshot);
        };
        if (update) {
            std::string expected, expectedGroup;
            if (!FieldString(body, "catalogHash", expected) || expected.empty() ||
                !FieldString(body, "groupHash", expectedGroup) || expectedGroup.empty() ||
                !SecureTokenEqual(expected, catalogHash) || !SecureTokenEqual(expectedGroup, revision()))
                return job.Fail(409, "group_hash_mismatch", "应用组或账号范围已变化，请重新读取");
            if (!ChangeGroup(job, group.get(), body, catalog, items)) return false;
        }
        auto hash = revision();
        root->obj.emplace_back("groupHash", JVar{JVar::T::Str, false, 0, 0, hash});
        root->obj.emplace_back("items", std::move(items));
        if (update) { root->obj.emplace_back("verified", JVar{JVar::T::Bool, true}); AppendVerification(*root, true, "configuration"); }
        return true;
    }, kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    response.json = SerializeJVar(*root);
}

// config.read / config.update 共同的目标解析。
bool ParseConfigTarget(const JVar& body, std::string& appId, long long& instanceIdx,
                       std::string& groupId, ToolResponse& response) {
    if (!FieldString(body, "appId", appId) || !IsValidAppId(appId)) {
        response.status = 400;
        response.json = ErrorJson("app_id_required", "必须携带合法 appId");
        return false;
    }
    if (!FieldInteger(body, "instanceIdx", instanceIdx) || instanceIdx < 0) {
        response.status = 400;
        response.json = ErrorJson("instance_idx_required", "必须携带非负整型 instanceIdx");
        return false;
    }
    if (const JVar* group = FindField(body, "groupId")) {
        if (group->t != JVar::T::Str || !IsValidGroupId(group->s)) {
            response.status = 422;
            response.json = ErrorJson("bad_group_id", "groupId 含非法字符");
            return false;
        }
        groupId = group->s;
    } else {
        groupId = "one_dragon";
    }
    return true;
}

void ToolConfigRead(const JVar& body, ToolResponse& response, bool load = false) {
    std::string expected;
    if (load) {
        CatalogData catalog;
        if (!CheckCatalogHash(body, catalog, response)) return;
        expected = catalog.Hash();
    }
    std::string appId, groupId;
    long long instanceIdx = -1;
    if (!ParseConfigTarget(body, appId, instanceIdx, groupId, response)) return;
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchHost(
        [data, appId, instanceIdx, groupId, load, expected](HostJob& job) {
            if (load && !RecheckCatalog(job, expected)) return false;
            HostReflector& host = g_state.host;
            if (!host.CollectCatalog(job, data->catalog)) return false;
            if (!data->catalog.HasInstance(instanceIdx)) return job.Fail(422, "unknown_instance", "实例不存在");
            if (load && groupId != data->catalog.defaultGroupId) {
                auto manager = host.Get(host.ctx, "app_group_manager");
                auto groups = host.Get(manager.get(), "_config_cache");
                if (!DictValue(groups.get(), std::to_string(instanceIdx) + "_" + groupId))
                    return job.Fail(422, "unknown_group", "只能加载默认组或宿主已登记的配置组。");
            }
            PyRef config(host.CachedConfig(job, appId, instanceIdx, groupId, load));
            if (!config) return false;
            auto values = host.Get(config.get(), "data");
            data->keyed = TypeIs(values.get(), g_py.pyDictType);
            if (!data->keyed) {
                data->configData = host.ConfigSections(config.get());
                return true;
            }
            return host.VarFromPython(job, values.get(), 0, data->configData);
        },
        kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    std::string configHash = CanonicalHash(data->configData);
    JVar masked = data->configData;
    MaskSensitive(masked);
    JVar maskedKeys{JVar::T::Arr};
    for (const auto& kv : data->configData.obj) {
        if (IsSensitiveKey(kv.first)) {
            maskedKeys.arr.emplace_back(JVar{JVar::T::Str, false, 0, 0, kv.first});
        }
    }
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, appId});
    root.obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, instanceIdx});
    root.obj.emplace_back("groupId", JVar{JVar::T::Str, false, 0, 0, groupId});
    root.obj.emplace_back("catalogHash", JVar{JVar::T::Str, false, 0, 0, data->catalog.Hash()});
    if (!data->keyed) {
        root.obj.emplace_back("configSections", std::move(data->configData));
        root.obj.emplace_back("configWritable", JVar{JVar::T::Bool, false});
        root.obj.emplace_back("note", JVar{JVar::T::Str, false, 0, 0,
            "此配置没有统一的键值表。仅展示可识别的分区结构，不支持直接修改。"});
        response.json = SerializeJVar(root);
        return;
    }
    root.obj.emplace_back("configHash", JVar{JVar::T::Str, false, 0, 0, configHash});
    root.obj.emplace_back("data", std::move(masked));
    root.obj.emplace_back("maskedKeys", std::move(maskedKeys));
    response.json = SerializeJVar(root);
}

void ToolConfigUpdate(const JVar& body, ToolResponse& response) {
    CatalogData catalog;
    if (!CheckCatalogHash(body, catalog, response)) return;
    std::string expectedConfigHash;
    if (!FieldString(body, "configHash", expectedConfigHash)) {
        response.status = 400;
        response.json = ErrorJson("config_hash_required", "config.update 必须携带 config.read 返回的 configHash");
        return;
    }
    std::string appId, groupId;
    long long instanceIdx = -1;
    if (!ParseConfigTarget(body, appId, instanceIdx, groupId, response)) return;
    const JVar* updates = FindField(body, "updates");
    if (!updates || updates->t != JVar::T::Arr || updates->arr.empty() || updates->arr.size() > 32) {
        response.status = 400;
        response.json = ErrorJson("updates_required", "updates 必须是 1-32 个 {key,value} 项");
        return;
    }
    struct UpdateItem {
        std::string key;
        JVar value;
    };
    std::vector<UpdateItem> items;
    for (const auto& raw : updates->arr) {
        if (raw.t != JVar::T::Obj || raw.obj.size() != 2) {
            response.status = 400;
            response.json = ErrorJson("bad_update_item", "每个更新项必须只含 key 与 value");
            return;
        }
        UpdateItem item;
        bool hasKey = false, hasValue = false;
        for (const auto& kv : raw.obj) {
            if (kv.first == "key") {
                if (kv.second.t != JVar::T::Str) {
                    response.status = 422;
                    response.json = ErrorJson("bad_config_key", "key 必须是字符串");
                    return;
                }
                item.key = kv.second.s;
                hasKey = true;
            } else if (kv.first == "value") {
                item.value = kv.second;
                hasValue = true;
            }
        }
        if (!hasKey || !hasValue) {
            response.status = 400;
            response.json = ErrorJson("bad_update_item", "每个更新项必须同时有 key 与 value");
            return;
        }
        if (item.key.empty() || item.key.size() > 64 || item.key.find(char(0)) != std::string::npos) {
            response.status = 422;
            response.json = ErrorJson("bad_config_key", "配置键必须是 1-64 字符");
            return;
        }
        if (IsSensitiveKey(item.key)) {
            response.status = 422;
            response.json = ErrorJson("sensitive_key_forbidden",
                                      "字段 " + item.key + " 属于通知账号或密钥类，禁止通过本桥读写");
            return;
        }
        if (IsForbiddenWriteKey(item.key)) {
            response.status = 422;
            response.json = ErrorJson("forbidden_key",
                                      "字段 " + item.key + " 涉及路径、脚本、流水线或启动命令，禁止通过本桥写入");
            return;
        }
        std::string why;
        if (!IsSafeWriteValue(item.value, 0, why)) {
            response.status = 422;
            response.json = ErrorJson("unsafe_config_value", "字段 " + item.key + " 的值被拒绝：" + why);
            return;
        }
        if (std::any_of(items.begin(), items.end(), [&](const auto& prev){ return prev.key == item.key; })) {
            response.status = 422;
            response.json = ErrorJson("duplicate_key", "同一字段只能修改一次");
            return;
        }
        items.push_back(std::move(item));
    }
    const AppEntry* entry = nullptr;
    for (const auto& app : catalog.apps) {
        if (app.appId == appId) entry = &app;
    }
    if (!entry) {
        response.status = 404;
        response.json = ErrorJson("app_not_found", "应用未注册：" + appId);
        return;
    }
    if (entry->internalApp) {
        response.status = 422;
        response.json = ErrorJson("internal_app_forbidden", "应用 " + appId + " 只能由宿主固定入口调用");
        return;
    }
    if (!catalog.HasInstance(instanceIdx)) {
        response.status = 422;
        response.json = ErrorJson("unknown_instance", "实例不存在，请以目录实例列表为准");
        return;
    }
    // configHash 校验、写入、回读核验在同一个主线程闭包内完成；
    // 写入或回读失败时尝试恢复原快照，并根据实际结果报告。items 按值捕获：
    // 排队/执行超时后闭包延迟执行也只碰自己的存储，不触碰调用方栈。
    auto data = std::make_shared<OpContext>();
    JobHub::Result result = DispatchHost(
        [data, appId, instanceIdx, groupId, expectedConfigHash, items, hash = catalog.Hash()](HostJob& job) {
            if (!RecheckCatalog(job, hash)) return false;
            HostReflector& host = g_state.host;
            PyRef config(host.CachedConfig(job, appId, instanceIdx, groupId));
            if (!config) return false;
            auto configData = host.Get(config.get(), "data");
            if (!TypeIs(configData.get(), g_py.pyDictType))
                return job.Fail(422, "config_not_keyed", "该配置根不是键值结构，不能通过本桥管理");
            JVar current;
            if (!host.VarFromPython(job, configData.get(), 0, current)) return false;
            if (expectedConfigHash.empty() || !SecureTokenEqual(expectedConfigHash, CanonicalHash(current)))
                return job.Fail(409, "config_hash_mismatch", "配置已变化，请重新读取后再更新");
            for (const auto& item : items) {
                auto original = FindField(current, item.key);
                if (!original)
                    return job.Fail(422, "unknown_config_key", "当前配置中没有字段 " + item.key);
                std::string reason;
                if (!IsSafeWriteValue(*original, 0, reason))
                    return job.Fail(422, "unsafe_original", "不能覆盖含受限内容或复杂结构的字段：" + item.key);
            }
            PyRef backup(g_py.PyDict_Copy(configData.get()));
            auto update = host.Get(config.get(), "update");
            auto save = host.Get(config.get(), "save");
            if (!backup || !update || !save) {
                g_py.PyErr_Clear();
                return job.Fail(503, "host_incompatible", "宿主缺少配置更新或保存能力");
            }
            auto rollback = [&](const std::string& message) {
                g_py.PyErr_Clear();
                if (g_py.PyObject_SetAttrString(config.get(), "data", backup.get()) == 0) {
                    PyRef saved(g_py.PyObject_CallObject(save.get(), nullptr));
                    if (saved)
                        return job.Fail(500, "config_write_failed", message + "，已将原配置交回宿主保存");
                }
                g_py.PyErr_Clear();
                return job.Fail(500, "outcome_unknown", message + "，恢复结果未知，请先核对配置");
            };
            for (const auto& item : items) {
                PyRef key(g_py.PyUnicode_FromString(item.key.c_str()));
                PyRef value(host.VarToPython(item.value));
                PyRef args(g_py.PyTuple_New(2));
                if (!key || !value || !args) return rollback("构造写入参数失败");
                g_py.PyTuple_SetItem(args.get(), 0, key.release());
                g_py.PyTuple_SetItem(args.get(), 1, value.release());
                PyRef applied(g_py.PyObject_CallObject(update.get(), args.get()));
                if (!applied) return rollback("宿主写入失败：" + item.key);
            }
            auto finalData = host.Get(config.get(), "data");
            if (!TypeIs(finalData.get(), g_py.pyDictType)) return rollback("无法回读配置");
            for (const auto& item : items) {
                auto observed = DictValue(finalData.get(), item.key);
                PyRef expected(host.VarToPython(item.value));
                if (!observed || !expected || g_py.PyObject_RichCompareBool(observed.get(), expected.get(), kPyEq) != 1)
                    return rollback("配置回读不一致：" + item.key);
            }
            JVar finalVar;
            if (!host.VarFromPython(job, finalData.get(), 0, finalVar)) return rollback("无法确认配置内容");
            data->newConfigHash = CanonicalHash(finalVar);
            if (data->newConfigHash.empty()) return rollback("无法确认配置版本");
            return true;
        },
        kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ApplyDispatchFailure(result, response);
        return;
    }
    JVar updated{JVar::T::Arr};
    for (const auto& item : items) {
        updated.arr.emplace_back(JVar{JVar::T::Str, false, 0, 0, item.key});
    }
    JVar root{JVar::T::Obj};
    root.obj.emplace_back("appId", JVar{JVar::T::Str, false, 0, 0, appId});
    root.obj.emplace_back("instanceIdx", JVar{JVar::T::Int, false, instanceIdx});
    root.obj.emplace_back("groupId", JVar{JVar::T::Str, false, 0, 0, groupId});
    root.obj.emplace_back("updated", std::move(updated));
    root.obj.emplace_back("configHash", JVar{JVar::T::Str, false, 0, 0, data->newConfigHash});
    root.obj.emplace_back("verified", JVar{JVar::T::Bool, true});
    AppendVerification(root, true, "configuration");
    response.json = SerializeJVar(root);
}

pudding::disclosure::Object CapabilitySnapshot() {
    namespace d = pudding::disclosure;
    d::Object snapshot;
    auto data = std::make_shared<OpContext>();
    auto result = DispatchHost([data](HostJob& job) { return g_state.host.CollectCatalog(job, data->catalog); }, kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) {
        ToolResponse failure; ApplyDispatchFailure(result, failure);
        d::Text(snapshot, L"snapshotError", failure.json); return snapshot;
    }
    d::Text(snapshot, L"catalogHash", data->catalog.Hash());
    d::Array items;
    for (const auto& app : data->catalog.apps) {
        auto item = d::Item("app." + app.appId, app.appName, "application", "宿主已注册应用；配置组和参数须读取当前目录详情", "runtime:applicationFactoryMap");
        d::Object args; d::Text(args, L"appId", app.appId);
        bool supported = !app.internalApp || app.appId == data->catalog.groupAppId;
        d::Route(item, "plugin.zzz.catalog.describe", args, supported,
            supported ? "" : "内部应用只供宿主固定入口使用");
        d::Flag(item, L"presentInHost", true); items.Append(item);
    }
    snapshot.Insert(L"items", items); return snapshot;
}

void ToolHostInspect(const pudding::disclosure::Object& args, ToolResponse& response) {
    namespace d = pudding::disclosure;
    if (!d::GapRequest(args)) { response.status = 400; response.json = winrt::to_string(d::GapError().Stringify()); return; }
    auto data = std::make_shared<d::Object>();
    auto result = DispatchHost([data, args](HostJob& job) {
        auto target = d::Text(args, L"target"); PyObject* root = nullptr;
        if (target == "modules") root = g_py.PyImport_GetModuleDict();
        else if (target == "context") {
            if (!g_state.host.LocateContext(job)) return false;
            root = g_state.host.ctx;
        } else if (target.rfind("module:", 0) == 0) {
            auto name = target.substr(7);
            if (name == "zzz_od" || name.rfind("zzz_od.", 0) == 0 || name == "one_dragon" || name.rfind("one_dragon.", 0) == 0)
                root = g_py.PyDict_GetItemString(g_py.PyImport_GetModuleDict(), name.c_str());
        }
        d::PythonView<PyObject> view(FindLoadedPython(), {"zzz_od", "one_dragon"});
        auto resolved = view.Root(target, g_py.PyImport_GetModuleDict(), root);
        *data = view.Inspect(resolved.get(), args); return true;
    }, kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) { ApplyDispatchFailure(result, response); return; }
    d::Text(*data, L"sessionId", std::to_string(g_sessionNonce.load()));
    response.json = winrt::to_string(data->Stringify());
}

void ToolHostDynamic(const std::string& route, const pudding::disclosure::Object& args, ToolResponse& response) {
    namespace d = pudding::disclosure;
    auto output = std::make_shared<d::Object>();
    auto result = DispatchHost([route, args, output](HostJob& job) {
        bool executing = false;
        try {
            bool prepare = route == "/host/prepare";
            if (!prepare && args.Size() != 1) throw std::invalid_argument("动态写入只接受预览票据");
            auto receipt = d::LoadReceipt(d::Text(args, prepare ? L"memberId" : L"planId"), prepare ? "member" : "plan");
            (void)d::LoadReceipt(d::Text(receipt, L"gapId"), "gap");
            auto target = d::Text(receipt, L"target");
            PyObject* known = target == "context" ? g_state.host.ctx : nullptr;
            d::PythonView<PyObject> view(FindLoadedPython(), {"zzz_od", "one_dragon"});
            auto root = view.Root(target, g_py.PyImport_GetModuleDict(), known);
            auto guard = [&job](const d::Object& selector, const d::Object& payload) -> std::string {
                auto member = d::Text(selector, L"member");
                if (IsSensitiveKey(member) || IsForbiddenWriteKey(member)) return "受限字段不能通过动态入口读写";
                if (d::Text(payload, L"operation") == "invoke" &&
                    (member == "run_application_async" || member == "run_application" || member == "stop_running" ||
                     member == "switch_context_pause_and_run" || member == "set_app_enable" || member == "set_app_order" ||
                     member == "set_one_dragon_app_enable" || member == "get_config"))
                    return "该入口已有常规任务或配置接口；不得绕过内部应用、实例和配置组校验";
                if (d::Text(payload, L"operation") == "invoke") {
                    CatalogData catalog;
                    bool available = g_state.host.CollectCatalog(job, catalog);
                    if (!available && (member.find("application") != std::string::npos || payload.GetNamedObject(L"keywords", d::Object{}).HasKey(L"appId") ||
                        payload.GetNamedObject(L"keywords", d::Object{}).HasKey(L"app_id"))) return "当前无法核对应用限制，不能动态提交应用运行";
                    if (available && d::AnyString(payload, [&catalog](const std::string& value) {
                        for (const auto& app : catalog.apps) if (app.internalApp && app.appId == value) return true;
                        return false;
                    })) return "动态参数不能选择内部应用";
                }
                auto path = selector.GetNamedArray(L"path", d::Array{});
                if (d::Text(payload, L"operation") == "set") for (auto part : path) {
                    auto name = winrt::to_string(part.GetString());
                    if (name == "_config_cache" || name == "data") return "已加载应用配置由常规版本化配置接口管理";
                }
                if (d::Text(payload, L"operation") == "set" &&
                    (member == "_run_state" || member == "is_context_stop" || member == "is_context_running" ||
                     member == "is_context_pause"))
                    return "不能直接改运行状态字段冒充启动、暂停或停止";
                return "";
            };
            if (prepare) *output = view.Prepare(root.get(), args, guard);
            else {
                auto expected = route == "/host/invoke" ? "invoke" : "set";
                if (d::Text(receipt.GetNamedObject(L"payload"), L"operation") != expected)
                    throw std::invalid_argument("执行入口与预览不一致");
                auto plan = d::LoadReceipt(d::Text(args, L"planId"), "plan", true);
                executing = true; *output = view.Execute(root.get(), plan, guard);
            }
        } catch (const std::exception&) {
            *output = d::Error(executing ? "outcome_unknown" : "invalid_receipt_or_arguments",
                executing ? "动态操作未获得完整结果，请核实现场，不重试" : "凭据过期、对象变化或参数无效，请重新检查");
        }
        return true;
    }, kDispatchWaitMs);
    if (result.outcome != DispatchOutcome::Executed || !result.ok) { ApplyDispatchFailure(result, response); return; }
    if (output->HasKey(L"error")) response.status = d::Text(output->GetNamedObject(L"error"), L"code") == "outcome_unknown" ? 504 : 409;
    response.json = winrt::to_string(output->Stringify());
}

void HandleTool(const std::string& path, const std::string& body, ToolResponse& response) {
    if (path.rfind("/runtime/", 0) == 0) {
        namespace d = pudding::disclosure;
        auto args = d::Object::Parse(winrt::to_hstring(body)); auto output = std::make_shared<d::Object>();
        auto result = DispatchHost([path, args, output](HostJob& job) {
            if (!g_state.host.LocateContext(job)) return false;
            static auto* runtime = new d::PythonRuntime<PyObject>(FindLoadedPython(), {"zzz_od", "one_dragon", "one_dragon_qt", "onnxocr"});
            *output = runtime->Handle(path, args, {{"context", g_state.host.ctx}}); return true;
        }, 30000);
        if (result.outcome != DispatchOutcome::Executed || !result.ok) { ApplyDispatchFailure(result, response); return; }
        response.status = output->HasKey(L"error") ? 409 : 200;
        response.json = winrt::to_string(output->Stringify()); return;
    }
    if (path == "/capabilities/search" || path == "/capabilities/describe" || path == "/host/inspect" || path == "/host/prepare" || path == "/host/invoke" || path == "/host/set") {
        try {
            auto args = pudding::disclosure::Object::Parse(winrt::to_hstring(body));
            if (path == "/host/inspect") ToolHostInspect(args, response);
            else if (path == "/host/prepare" || path == "/host/invoke" || path == "/host/set") ToolHostDynamic(path, args, response);
            else response.json = winrt::to_string(pudding::disclosure::Query(path, args,
                pudding::disclosure::kContracts, CapabilitySnapshot, pudding::disclosure::kContractVersion).Stringify());
        } catch (...) { response.status = 400; response.json = ErrorJson("invalid_request", "无效的诊断或分页参数"); }
        return;
    }
    JVar parsed;
    if (!ParseBodyObject(body, parsed, response)) return;
    if (path == "/status") ToolStatus(parsed, response);
    else if (path == "/catalog/search") ToolCatalogSearch(parsed, response);
    else if (path == "/catalog/describe") ToolCatalogDescribe(parsed, response);
    else if (path == "/api/read") ToolApiRead(parsed, response);
    else if (path == "/api/invoke") ToolApiInvoke(parsed, response);
    else if (path == "/records/list" || path == "/group/preview") ToolRecords(parsed, path == "/group/preview", response);
    else if (path == "/group/read" || path == "/group/update") ToolGroup(parsed, path == "/group/update", response);
    else if (path == "/config/read") ToolConfigRead(parsed, response);
    else if (path == "/config/load") ToolConfigRead(parsed, response, true);
    else if (path == "/config/update") ToolConfigUpdate(parsed, response);
    else if (path == "/bridge/stop") {
        // 管理路由：只停桥的 HTTP 服务与引用，绝不结束宿主进程。
        response.json = "{\"stopped\":true}";
    } else {
        response.status = 404;
        response.json = ErrorJson("route_not_found", "未知路由：" + path);
    }
}

// ----------------------------------------------------------------------
// WinSock 服务：仅 127.0.0.1，线程与读写都带超时
// ----------------------------------------------------------------------

// 循环发送直到全部发出或连接失败；不把 partial send 当成功。
bool SendAll(SOCKET client, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int wrote = ::send(client, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (wrote <= 0) return false;
        sent += static_cast<size_t>(wrote);
    }
    return true;
}

void ServeConnection(SOCKET client, uint64_t generation) {
    g_requestGeneration = generation;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    DWORD timeout = 5000;
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout));
    ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout));
    std::string raw;
    raw.reserve(2048);
    HttpRequest request;
    bool complete = false;
    char buffer[4096];
    while (raw.size() <= kMaxHeaderBytes + kMaxBodyBytes) {
        int got = ::recv(client, buffer, sizeof(buffer), 0);
        if (got <= 0) break;
        raw.append(buffer, static_cast<size_t>(got));
        if (ParseHttpRequest(raw, request)) {
            complete = true;
            break;
        }
        if (request.tooLarge || request.malformed) break;
    }
    int status = 200;
    std::string payload;
    if (!g_state.running.load() || generation != g_sessionGeneration.load()) {
        // 桥正在停止：新请求一律拒绝，不吞请求也不假装修好了。
        status = 503;
        payload = ErrorJson("bridge_stopping", "桥正在停止，不再接受新请求");
    } else if (request.tooLarge) {
        status = 413;
        payload = ErrorJson("body_too_large", "请求超过大小上限");
    } else if (request.malformed || !complete) {
        status = 400;
        payload = ErrorJson("bad_request", "请求不完整或格式非法");
    } else if (request.method != "POST" && request.path != "/mcp") {
        status = 405;
        payload = ErrorJson("method_not_allowed", "本桥所有工具路由都要求 POST");
    } else if (const char* guard = g_state.VerifyRequest(request)) {
        status = std::strcmp(guard, "unauthorized") == 0 ? 401 : 403;
        payload = ErrorJson(guard, std::strcmp(guard, "unauthorized") == 0
                                      ? "缺少或错误的访问令牌"
                                      : std::strcmp(guard, "bad_host") == 0
                                            ? "Host 头不符合本桥监听地址"
                                            : "拒绝携带浏览器来源头的请求");
    } else if (request.path == "/mcp" && request.method != "POST") {
        status = 405;
        payload = ErrorJson("method_not_allowed", "MCP 端点只接受 POST");
    } else {
        ToolResponse response;
        try {
            if (request.path == "/mcp") {
                const auto reply = pudding::mcp::Handle(
                    request.body, request.mcpProtocolVersion,
                    [](const std::string& route, const std::string& body) {
                        ToolResponse tool;
                        HandleTool(route, body, tool);
                        return pudding::mcp::HttpReply{tool.status, tool.json};
                    });
                response.status = reply.status;
                response.json = reply.body;
            } else {
                HandleTool(request.path, request.body, response);
            }
        } catch (...) {
            // 不吞异常假装成功；连接层兜底转为 500。
            response.status = 500;
            response.json = ErrorJson("internal_error", "工具处理发生未预期异常");
        }
        status = response.status;
        payload = response.json;
    }
    std::string out = BuildHttpResponse(status, payload, status == 405 && request.path == "/mcp");
    SendAll(client, out);
    ::closesocket(client);
    g_state.jobs.ForgetExpired();
    const bool stopRequested = request.path == "/bridge/stop" && status == 200;
    g_state.activeConnections.fetch_sub(1);
    if (stopRequested) {
        StopBridgeCore();  // 响应已发出后再停服务；不会结束宿主进程
    }
}

void AcceptLoop(SOCKET listener, uint64_t generation) {
    while (g_state.running.load() && generation == g_sessionGeneration.load()) {
        sockaddr_in peer{};
        int peerSize = sizeof(peer);
        SOCKET client = ::accept(listener, (sockaddr*)&peer, &peerSize);
        if (client == INVALID_SOCKET) {
            if (!g_state.running.load() || generation != g_sessionGeneration.load()) break;
            continue;
        }
        if (peer.sin_family != AF_INET || peer.sin_addr.S_un.S_addr != htonl(INADDR_LOOPBACK)) {
            ::closesocket(client);
            continue;
        }
        if (g_state.activeConnections.load() >= kMaxConnections) {
            // 并发上限：直接拒绝，防止线程堆积。
            std::string busy = BuildHttpResponse(503, ErrorJson("busy", "并发请求过多，请稍后重试"));
            SendAll(client, busy);
            ::closesocket(client);
            continue;
        }
        g_state.activeConnections.fetch_add(1);
        try {
            std::thread(ServeConnection, client, generation).detach();
        } catch (...) {
            g_state.activeConnections.fetch_sub(1);
            ::closesocket(client);
        }
    }
}

// 桥生命周期：Idle → Starting → Running → Stopping → Idle。
// Start 并发或重复调用被拒绝，Stop 可重入。
enum class BridgePhase { Idle, Starting, Running, Stopping };
std::atomic<BridgePhase> g_bridgePhase{BridgePhase::Idle};

uint32_t StartBridgeCore(const ZzzBridgeConfig& config) {
    BridgePhase expected = BridgePhase::Idle;
    if (!g_bridgePhase.compare_exchange_strong(expected, BridgePhase::Starting)) {
        return 130;  // 已在启动、运行或停止中：拒绝双启动
    }
    auto giveUp = []() { g_bridgePhase.store(BridgePhase::Idle); };
    if (config.abiVersion != ZZZ_BRIDGE_ABI_VERSION) { giveUp(); return 101; }
    if (config.port == 0) { giveUp(); return 102; }
    size_t tokenLength = 0;
    while (tokenLength < ZZZ_BRIDGE_TOKEN_CHARS - 1 && config.token[tokenLength] != L'\0') ++tokenLength;
    if (tokenLength < 16) { giveUp(); return 103; }  // 令牌过短直接拒绝
    std::string token;
    token.reserve(tokenLength);
    for (size_t i = 0; i < tokenLength; ++i) {
        wchar_t wide = config.token[i];
        if (wide < 0x21 || wide > 0x7E) { giveUp(); return 104; }  // 令牌只接受可见 ASCII
        token.push_back(static_cast<char>(wide));
    }
    // 模块 pin：注入后本 DLL 保持映射到宿主退出，迟到的 pending 回调
    // 绝不会跳进已卸载的代码。
    HMODULE self = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                              reinterpret_cast<LPCWSTR>(&StartBridgeCore), &self)) {
        // pin 失败不致命：DLL 本就无人显式卸载。
        (void)self;
    }
    HMODULE pythonDll = FindLoadedPython();
    if (!pythonDll) { giveUp(); return 110; }  // 目标进程没有已加载的 CPython
    if (!ResolvePythonApi(pythonDll)) { giveUp(); return 111; }
    if (!g_py.Py_IsInitialized || !g_py.Py_IsInitialized() || (g_py.Py_IsFinalizing && g_py.Py_IsFinalizing())) { giveUp(); return 112; }
    // 验证并启用 Qt 队列 poster：宿主必须已加载 PySide6 且存在现存
    // QApplication 实例；失败即拒绝启动（fail closed），不降级 pending 路线。
    {
        PyGilState posterGil = g_py.PyGILState_Ensure();
        bool posterReady = EnsureQtPoster() || EnsureAsyncPoster();
        g_py.PyGILState_Release(posterGil);
        if (!posterReady) { giveUp(); return 105; }
        if (!g_postCall) g_postCall = &ZzzPostViaQt;
    }
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { giveUp(); return 120; }
    SOCKET listenSocket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET) { giveUp(); ::WSACleanup(); return 121; }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 仅回环
    address.sin_port = htons(static_cast<u_short>(config.port));
    BOOL exclusive = TRUE;
    ::setsockopt(listenSocket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&exclusive, sizeof(exclusive));
    if (::bind(listenSocket, (sockaddr*)&address, sizeof(address)) == SOCKET_ERROR ||
        ::listen(listenSocket, 8) == SOCKET_ERROR) {
        ::closesocket(listenSocket);
        giveUp();
        ::WSACleanup();
        return 122;
    }
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
    }
    uint64_t nonce = 0;
    if (::BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        ::closesocket(listenSocket);
        ::WSACleanup();
        giveUp();
        return 113;
    }
    g_sessionNonce.store(nonce);
    pudding::disclosure::ResetReceipts();
    const uint64_t generation = g_sessionGeneration.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(g_state.authMutex);
        g_state.port = static_cast<uint16_t>(config.port);
        g_state.token = std::move(token);
    }
    g_state.listenSocket = listenSocket;
    g_state.running.store(true);
    g_bridgePhase.store(BridgePhase::Running);
    std::thread(AcceptLoop, listenSocket, generation).detach();
    return 0;
}

uint32_t StopBridgeCore() {
    BridgePhase expected = BridgePhase::Running;
    if (!g_bridgePhase.compare_exchange_strong(expected, BridgePhase::Stopping)) {
        return 0;  // 未运行或已在停止：可重入
    }
    g_state.running.store(false);       // 新请求随即收到 bridge_stopping
    g_sessionGeneration.fetch_add(1);
    g_state.jobs.CancelQueued();
    ::closesocket(g_state.listenSocket);
    g_state.listenSocket = INVALID_SOCKET;
    // 等待存量连接线程结束（有限窗口）；超时不再等待，线程按自身超时退出。
    for (int waited = 0; waited < 100 && g_state.activeConnections.load() > 0; ++waited) {
        ::Sleep(20);
    }
    // 执行中的主线程闭包不强行打断：状态由调用方语义（unknown）覆盖。
    // 取消的 queued ticket 留给 CPython 迟到回调自行回收，绝不在此删除。
    // 已执行的回调仍可持有上下文；与已 pin 的 DLL 一同保留到进程退出。
    g_state.jobs.ForgetExpired();
    ::WSACleanup();
    g_bridgePhase.store(BridgePhase::Idle);
    return 0;
}
