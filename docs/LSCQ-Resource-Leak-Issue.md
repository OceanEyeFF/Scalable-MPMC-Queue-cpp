# LSCQ测试资源泄漏问题记录

**日期：** 2026-01-28
**发现者：** 幽浮喵 ฅ'ω'ฅ
**状态：** 待修复（明天处理）

---

## 问题概述

测试 `LSCQ_Concurrent.StressTestManyThreadsLargeWorkload` 存在**资源泄漏或状态残留问题**，导致连续运行时第二次及后续运行会死锁超时。

## 问题表现

### 症状

当连续运行该测试时：
- **第1次运行：** ✅ PASSED (约0.20秒内完成)
- **第2次及后续运行：** ❌ TIMEOUT (120秒超时，测试挂起)

### 测试结果

```
Testing: LSCQ_Concurrent.StressTestManyThreadsLargeWorkload
Run 1/3... PASSED (0.1996664s)
Run 2/3... FAILED (120.0998802s) - TIMEOUT
Run 3/3... FAILED (120.0891823s) - TIMEOUT
```

### 环境差异

| 运行方式 | 结果 |
|---------|------|
| 独立的单次ctest调用（10次验证） | 每次都在 0.06s 内完成 ✅ |
| 同一进程内连续运行 | 第1次成功，后续全部超时 ❌ |

## 技术分析

### 测试代码位置
- **文件：** `tests/unit/test_lscq.cpp`
- **行号：** 298-360
- **测试名：** `TEST(LSCQ_Concurrent, StressTestManyThreadsLargeWorkload)`

### 测试参数
```cpp
constexpr std::size_t kNumThreads = 16;
constexpr std::uint64_t kOpsPerThread = 50'000;
constexpr std::uint64_t kTotal = kNumThreads * kOpsPerThread;  // 800,000 operations
```

### 可能的问题原因

1. **资源未释放：**
   - 测试结束后线程资源未正确清理
   - LSCQ内部节点未完全释放
   - ObjectPool中的对象未回收

2. **全局状态污染：**
   - 静态变量或thread_local变量未重置
   - SCQP底层的threshold状态残留
   - CAS2 fallback锁状态异常

3. **死锁条件：**
   - 第一次运行后某些锁或同步原语处于异常状态
   - 队列内部的head/tail指针未正确重置

## 相关测试状态

### 已验证稳定的测试（可启用）

1. ✅ **LSCQ_Concurrent.MPMC_CorrectnessBitmap**
   - 10次连续运行：10/10 通过
   - 平均时间：0.06秒
   - 无超时问题

2. ✅ **LSCQ_ASan.ConcurrentEnqueueDequeueNoDataRace**
   - 10次连续运行：10/10 通过
   - 平均时间：0.06秒
   - 无超时问题

3. ❌ **LSCQ_Concurrent.StressTestManyThreadsLargeWorkload**
   - 存在资源泄漏问题
   - **不建议启用**

### 已启用的稳定测试（今日完成）

**SCQ测试（3个）：**
- `SCQ_Concurrent.ProducersConsumers16x16_1M_NoLossNoDup_Conservative`
- `SCQ_Stress.ThresholdExhaustionThenBurstEnqueue_AllThreadsEnqueue`
- `SCQ_Stress.Catchup_30Enq70Deq_QueueNonEmptyStillWorks`

**SCQP测试（8个）：**
- `SCQP_Concurrent.DEBUG_4P4C_256_FindCriticalPoint`
- `SCQP_Concurrent.DEBUG_4P8C_256_UnbalancedConsumers`
- `SCQP_Concurrent.ProducersConsumers16x16_1K_NoLossNoDup_Fallback`
- `SCQP_Concurrent.DEBUG_16P16C_1K_ReasonableQueueSize`
- `SCQP_Concurrent.ProducersConsumers16x16_1K_NoLossNoDup_NativeCAS2`
- `SCQP_Stress.ThresholdExhaustionThenBurstEnqueue_AllThreadsEnqueue`
- `SCQP_Stress.Catchup_30Enq70Deq_QueueNonEmptyStillWorks`
- `SCQP_Performance.QueueSizeComparison_12P12C_1200_5900X`

## 调试建议

### 明天的调试步骤

1. **检查析构函数：**
   ```cpp
   // 在 LSCQ 析构函数中添加日志
   ~LSCQ() {
       std::cout << "LSCQ destructor called" << std::endl;
       // 检查是否正确释放所有节点
   }
   ```

2. **检查线程清理：**
   ```cpp
   // 确保所有线程都正确join
   for (auto& t : threads) {
       if (t.joinable()) {
           t.join();
       }
   }
   ```

3. **检查ObjectPool状态：**
   ```cpp
   // 在测试结束前打印统计
   std::cout << "Active objects: " << pool.GetActiveCount() << std::endl;
   std::cout << "Free objects: " << pool.GetFreeCount() << std::endl;
   ```

4. **使用AddressSanitizer：**
   ```bash
   # 编译时启用ASan
   cmake -DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON ..
   ctest -R StressTestManyThreadsLargeWorkload
   ```

5. **使用ThreadSanitizer：**
   ```bash
   # 编译时启用TSan
   cmake -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON ..
   ctest -R StressTestManyThreadsLargeWorkload
   ```

6. **添加TearDown清理：**
   ```cpp
   class LSCQConcurrentTest : public ::testing::Test {
   protected:
       void TearDown() override {
           // 确保所有全局状态被重置
           // 等待所有后台线程结束
           std::this_thread::sleep_for(std::chrono::milliseconds(100));
       }
   };
   ```

### 可疑代码区域

**测试代码 (test_lscq.cpp:298-360)：**
```cpp
TEST(LSCQ_Concurrent, StressTestManyThreadsLargeWorkload) {
    // ...

    // 线程创建
    for (std::size_t i = 0; i < kNumThreads; ++i) {
        threads.emplace_back([&, tid = i]() {
            // ... 线程工作
        });
    }

    // 线程join
    for (auto& t : threads) {
        t.join();  // ← 这里可能有问题？
    }

    // 队列清理
    // ← 缺少显式清理？
}
```

**LSCQ析构函数：**
- 检查 `include/lscq/lscq.hpp` 中的析构函数实现
- 确认所有内部SCQP节点都被正确释放

**ObjectPool：**
- 检查 thread_local 对象的清理
- 确认线程退出时local cache被正确回收

## 复现步骤

```bash
cd E:\gitee\Scaleable-MPMC-Queue-cpp\build

# 方法1：PowerShell脚本（推荐）
powershell -ExecutionPolicy Bypass -File test_single_lscq.ps1

# 方法2：手动连续运行3次
ctest -R "^LSCQ_Concurrent.StressTestManyThreadsLargeWorkload$" -C Release --timeout 120
ctest -R "^LSCQ_Concurrent.StressTestManyThreadsLargeWorkload$" -C Release --timeout 120
ctest -R "^LSCQ_Concurrent.StressTestManyThreadsLargeWorkload$" -C Release --timeout 120
```

## 相关提交

- **ddc9cea** - test: enable verified stable SCQ and SCQP tests (今日完成)
- **5143265** - fix: delete MixedWorkloadPattern test (删除有问题的测试)
- **4636f75** - fix: delete SymmetricProducerConsumer test (删除有问题的测试)
- **74b1d93** - fix: TSan data race in PoolDestruction tests (修复TSan问题)

## 待办事项

- [ ] 明天使用ASan/TSan调试该测试
- [ ] 定位资源泄漏的具体位置
- [ ] 修复资源泄漏问题
- [ ] 验证修复后的测试稳定性（10次连续运行）
- [ ] 考虑是否启用另外两个稳定的LSCQ测试

---

**记录时间：** 2026-01-28 晚
**下次处理：** 2026-01-29

浮浮酱期待明天和主人一起修复这个问题喵～ ฅ'ω'ฅ
