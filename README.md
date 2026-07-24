# TrafficMonitor WebDAV 备份插件

这是一个适用于 TrafficMonitor 的纯 Win32 C++ 插件，用于通过 WebDAV 备份和恢复 TrafficMonitor 的设置、历史数据、已安装插件以及皮肤。

## 功能

- 在 TrafficMonitor 插件菜单中提供命令：
  - `备份到 WebDAV`
  - `从 WebDAV 恢复`
  - `WebDAV 备份配置`
- 备份内容：
  - TrafficMonitor 程序目录中的 `config.ini`、`global_cfg.ini`、`history_traffic.dat`、`history_traffic.dat.bak` 等文件
  - TrafficMonitor 程序目录中的 `plugins`、`skins` 目录
- 备份文件会打包为带时间戳文件名的 zip 后通过 WebDAV `PUT` 上传。
- 恢复时会从配置的 WebDAV 远端路径中下载最新备份 zip，并解压覆盖到对应目录。
- 配置窗口提供连接测试；WebDAV 连接参数变更后需要重新测试，已测试并保存的配置可直接修改其他选项。
- 可配置远端保留备份份数，默认保留 3 份。
- 可配置定时自动备份，定时规则使用 5 段 cron 表达式。

## 使用说明

插件 DLL 位数必须和 TrafficMonitor 主程序一致：32 位 TrafficMonitor 使用 `Win32` 产物，64 位 TrafficMonitor 使用 `x64` 产物。

将 DLL 复制到 TrafficMonitor 程序目录下的 `plugins` 目录中，然后重启 TrafficMonitor。

## 配置

首次加载插件后，在 TrafficMonitor 插件管理窗口点击 `选项`，或在插件菜单中点击 `WebDAV 备份配置`，即可打开可视化配置窗口。保存后，插件会在配置目录中写入：

```text
TrafficMonitorWebDavBackup.ini
```

示例：

```ini
[webdav]
url=
path=/TrafficMonitor
username=your-user
password=your-password

[backup]
include_config_dir=1
include_plugins=1
include_skins=1
include_history=1
keep_count=3

[schedule]
enabled=0
cron=0 3 * * *
```

`url` 填 WebDAV 服务地址或根目录，默认留空；`path` 只填远端目录路径，默认 `/TrafficMonitor`，不需要填写最终备份文件名。插件会自动生成类似 `TrafficMonitorBackup-20260724-153000.zip` 的文件名。旧版本中直接写到 zip 文件名的完整 URL 或 `path` 仍可读取，保存配置后会转换为目录路径。

`keep_count` 为远端保留备份份数，默认 `3`。备份成功后，插件会尝试清理远端目录中较旧的自动备份文件。

`[schedule]` 中 `enabled=1` 时启用定时自动备份；`cron` 使用 5 段格式：`分 时 日 月 周`。支持 `*`、`,`、`-`、`/` 和日/周字段中的 `?`，例如 `0 3 * * *` 表示每天 03:00 备份，`*/30 * * * *` 表示每 30 分钟备份一次。插件按分钟检查表达式，同一分钟只会触发一次；如果已有备份正在执行，会跳过本次定时触发。

## 注意

- 恢复会覆盖本地配置文件和插件文件。建议先退出 TrafficMonitor，再使用插件测试器或临时实例恢复；如果在运行中恢复，部分配置可能需要重启 TrafficMonitor 才会生效。
- 密码目前明文保存在插件 ini 文件中。请确保 Windows 用户目录权限可信。
- WebDAV 服务器需要支持 `PUT`、`GET`、`PROPFIND`、`DELETE`。若目录不存在，插件会尝试使用 `MKCOL` 创建远端目录。
