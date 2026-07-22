# OpenVela Gemini-S1 项目源码说明

本仓库保留赛题 README，并以 OpenVela `trunk-5.4` 为基线提交本项目修改过的源码、
板级配置、测试和设计文档。

原始开发目录由 Android `repo` 管理，包含多个独立 Git 仓库、约 15 GB 的 `.repo`
对象库、预编译工具链及数 GB 构建产物。为避免上传无法审查或无法复现的缓存内容，
本仓库采用源码 overlay 形式：仓库中的 `apps/`、`nuttx/`、`tests/`、`vendor/` 和
`docs/` 路径可直接覆盖到官方 `trunk-5.4` 工作区的同名路径。

## 基线

- OpenVela manifest: `trunk-5.4`
- 上游源码：https://gitee.com/open-vela
- 许可证：Apache License 2.0；各上游组件仍遵循其目录内原有许可证

## 已排除内容

- `.repo` 元数据和 Git 对象
- `cmake_out`、目标文件、静态库、固件镜像等构建产物
- `prebuilts` 编译器、QEMU 和其他预编译工具
- Python 缓存、编辑器/编译器备份文件及本机绝对路径配置
- 本地 Agent 规划和工作记录

这些排除项均可通过官方源码同步、工具安装或重新构建得到，不属于本项目提交源码。
