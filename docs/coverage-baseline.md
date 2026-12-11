# 核心覆盖率基线（T8.1）

口径：`src/core/**` 的行覆盖率，下限 70%（SRS 表 2-3）。门禁脚本
`tools/check_coverage_threshold.py` 对 Cobertura 报告按 `(filename, line)`
去重（OpenCppCoverage 会为每个函数/分部类重复输出同一行），空报告直接判失败。

## 实测（2026-12-11，Windows 11 / MSVC 19.4x / Release）

- 构建：`cmake --preset vs-x64-cov`（`/O2 /Ob1 /Zi`，独立 `build/vs-x64-cov`）
- 采集：`OpenCppCoverage --sources src\core --modules build\vs-x64-cov\Release --cover_children -- ctest --test-dir build\vs-x64-cov -C Release -R "^utest_"`
- 结果：53 项 `utest_*` 全通过；**80.9%**（10,112 / 12,494 行，58 个源文件）。
  报告根节点未去重值为 81.7%，门禁输出去重后的 80.9%。
- 报告：`coverage-core-all.xml`（临时产物，不入库）

## 复现

```powershell
cmake --preset vs-x64-cov
cmake --build build\vs-x64-cov --config Release -j 2
OpenCppCoverage.exe --sources "$PWD\src\core" --modules "$PWD\build\vs-x64-cov\Release" `
  --cover_children --export_type "cobertura:$PWD\coverage-core-all.xml" -- `
  ctest --test-dir build\vs-x64-cov -C Release -R "^utest_" --output-on-failure
python tools\check_coverage_threshold.py coverage-core-all.xml --min 0.70
```

CI 的 `coverage` job 使用同一套命令（Ninja 构建目录、全量 `utest_*`），
低于 70% 即阻断。
