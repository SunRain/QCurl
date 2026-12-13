# PIMPL 与 Shared-Data 规范

适用于 QCurl 的 public / library-facing 类型，统一值数据与运行时资源的布局、命名及不完整类型处理。从 2.1 起，同线 patch 的公共布局须满足[版本与兼容政策](release/versioning-and-compatibility.md)；PIMPL 有助于隐藏实现，但自身不是二进制兼容证明，不为建立承诺而全库重构。

## 1. 选择类型模式

| 类型职责 | 布局 | 数据边界 |
| --- | --- | --- |
| 配置、协议参数、序列化状态等轻量值类型 | `FooData` + `QSharedDataPointer<FooData>` | 只承载值语义数据，可 copy-on-write，不持有运行时句柄 |
| QObject、manager、reply、logger、middleware、runtime service | `FooPrivate` + d-pointer | 持有线程、事件循环、socket、timer、libcurl handle、锁、队列、缓存等运行时状态 |

`Foo` 表示实际类名，不能保留嵌套裸 `Data` / `Private`。不引入 `QCPimpl.h`、`QCURL_DECLARE_DPTR`、`QCURL_DECLARE_SHARED_DATA` 等自定义 helper 宏或兼容 wrapper；显式类型名便于审查，不为无关私有实现机械增加 ABI 包装。

## 2. 值类型的正向模式

2.4 的公共非模板隐式共享值类型仍在公共类中持有 `QSharedDataPointer<FooData> d`，`FooData` 只在实现中定义。特殊成员和成员交换的实现归属如下：

| 操作 | 定义与约束 |
| --- | --- |
| 构造、析构、拷贝 | 在可见完整 data 类型的源文件中定义，公共头不暴露 data 布局 |
| move 构造、move 赋值 | 公共头声明并保留 `noexcept`，在完整 Data 可见的库内源文件中定义；转移共享状态，不执行 detach、不分配新 Data |
| `swap(Foo &other) noexcept` | 公共头声明，库内定义；交换共享持有者，不执行 detach、不分配新 Data |
| `Q_DECLARE_SHARED_NS_EXT(QCurl, Foo)` | 放在完整公共类型之后、命名空间外，保留 Qt 可重定位属性及 QCurl 命名空间内的 ADL swap；宏生成的头内 swap 仅转发到库内成员 swap |
| 会 detach 的 mutator | 不承诺 `noexcept`，也不因此承诺内存耗尽可恢复 |

原来类内 `= default` 的 move 可在源文件中以等价形式定义；已有 move-and-swap 实现保持释放顺序、自移动和移后行为。移动赋值可能释放目标旧状态，不能把“不分配新 Data”解释为没有析构工作。实现仍归原组件：Blocking Extras 编入 Core，TestSupport 保持静态组件，不集中建立跨组件值操作库。

QSharedDataPointer 析构特化按仍存的头内完整类型依赖逐类决定，不再一概要求。只有公共 inline 构造、赋值、工厂或异常清理仍需实例化共享数据析构时，才使用 Qt 公开的 `QT_DECLARE_QSDP_SPECIALIZATION_DTOR_WITH_EXPORT`，并在完整 Data 可见的实现中配对 `QT_DEFINE_QSDP_SPECIALIZATION_DTOR`。相关操作全部外置且依赖消失后，本版发布前可成对移除声明和定义，让普通模板实例化留在库内；不能只删一端，也不手写引用计数释放算法。

不能通过安装私有 Data 头或引入 `Qt6::CorePrivate` 绕过边界。完整形式以 [QCNetworkRequest 公共头](../../src/QCNetworkRequest.h)及其[实现](../../src/QCNetworkRequest.cpp)为例，并由四组件的独立安装消费者编译、链接及运行验证；源码树 traits 通过不足以证明入口已导出或不完整类型可被独立消费。

一般移后对象只保证可析构和重新赋值。`QCNetworkCacheMetadata`、`QCNetworkCacheRequestKey`、`QCNetworkCacheLookupResult`、`QCNetworkCacheClearResult` 四个缓存值的移后 getter 返回默认值，setter 按需重建默认 Data 后写入；这不保留移前内容，也不能外推到所有类型，见[2.4 迁移说明](../user/migration-2.4.md#shared-values)。

非 `const` 写路径使用 `QSharedDataPointer` 自带的 detach 语义，不手写无意义的 `d.detach()`；纯读取优先 `constData()`，拒绝非法值前不提前 detach。setter 参数遵循[Qt/KDE 参数规范](../../Qt6_CPP17_Coding_Style/cn/Qt6_KDE_API_Parameter_Style.md)。

`QCWebSocketCommandResult::accepted(qint64) noexcept` 保留独立工厂合同；创建结果可能分配，不承诺内存耗尽可恢复，不能据此给会 detach 的 setter 重新添加 `noexcept`。

## 3. 运行时类的正向模式

```cpp
class FooPrivate;

class QCURL_EXPORT Foo : public QObject
{
    Q_OBJECT

public:
    explicit Foo(QObject *parent = nullptr);
    ~Foo() override;

private:
    Q_DECLARE_PRIVATE(Foo)
    QScopedPointer<FooPrivate> d_ptr;
};
```

运行时资源放入 `FooPrivate` 或其他私有实现，不放入 `FooData`。d-pointer 持有不完整类型时，析构必须在源文件 out-of-line 定义。

## 4. 公共头与升级边界

两种模式都只在公共头保留表达合同所需的最小 include；libcurl easy/multi/share handle 属于源文件或私有实现，不能泄漏到安装面。禁止泄漏项和完整安装头边界只在[公共头与安装边界](architecture/public-header-boundary.md)维护。

成员 swap 外置不禁止稳定的头内薄转发：ADL swap 可调用成员 swap，比较运算符可转发到库内 `comparesEqual()`，`!=` 可保留固定取反。依赖任意下游类型 `T` 的开放模板保留最小必要定义，非模板核心继续在库内；移动到公共 `.tpp` 不改变下游实例化边界。被这些 inline／模板调用的 helper、必要析构特化及回调协议仍是实际链接和生命周期合同，即使 helper 声明位于 `private:` 或为 friend。

move 外置不改变对象大小、对齐、共享持有者表示或 Qt 可重定位属性的约束；Qt 容器按字节重定位时可能绕过 move，不能依赖每次地址变化都进入库内 move。以后发布同线 patch 时也不能随意删除已发布的库内入口；替换 shared 库不会更新旧调用方已内联的代码或静态消费者中的实现。

Retry/TLS/Proxy/Timeout accessor 在 v1.0.0 已存在，不把旧 public-field 教程重新列为新增能力。当前调用方变化见[迁移到 2.4](../user/migration-2.4.md)，本页只定义现行实现规范。

## 5. 验证与人工评审分工

public-api guardrail 对安装头自动阻止 `QCPimpl.h`、`QCURL_DECLARE_DPTR(` 和 `QCURL_DECLARE_SHARED_DATA(`。现有布局扫描检查不完整持有者的特殊成员声明及库内定义，不再因存在析构特化而允许 inline／类内 defaulted move；注释和字符串中的文本不能充当源文件定义。

该扫描不覆盖成员 swap，也不能证明析构特化是否仍被其他 inline 路径需要、`noexcept` 是否正确或调用是否会 detach。成员 swap 的外置、薄转发和开放模板边界、类型职责与命名、setter 参数及局部风格仍需人工评审，实际导出、COW、自移动、移后合同及 Qt 容器重定位由既有安装消费者和相关行为测试验证。不增加全局“公共头禁止函数体”规则，也不把 regex 扫描通过当作 ABI 证明。

检查命令见[构建与测试](build-and-test.md)，安装 consumer 与 public header 验证入口见[公共头边界](architecture/public-header-boundary.md)。
