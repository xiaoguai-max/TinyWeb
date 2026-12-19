# TinyWeb

一个用 C++17 编写、可直接在 Linux 上运行的小型文件服务器。浏览器打开页面后可以拖拽上传、查看文件列表、搜索和下载文件。

![TinyWeb desktop UI](docs/screenshot-desktop.png)

<p>
  <img src="docs/screenshot-mobile.png" alt="TinyWeb mobile UI" width="300">
</p>

## 功能

- 网页端选择文件或拖拽上传，显示每个文件的上传进度、完成/失败状态，可取消等待中的任务。
- 上传内容以流式方式写入临时文件，不会把整个文件读进内存；服务收到完整的 multipart 结尾后才把临时文件重命名为正式文件。
- 同名文件自动编号（`报告.pdf`、`报告 (1).pdf`……），不会覆盖已有文件。
- 文件库支持按名称搜索、刷新、修改时间展示和下载。
- 网页资源（HTML、CSS、JS、SVG）编译时嵌入可执行文件，部署时只需要一个二进制文件和一个上传目录。
- 统一的访问日志输出到标准输出，适合配合 systemd/journald 使用。
- 路径穿越、文件名注入、相互矛盾的 `Content-Length`/`Transfer-Encoding`、符号链接等常见问题做了基础防护。

## 用到的技术

| 层面 | 技术 | 说明 |
| --- | --- | --- |
| 语言/标准库 | C++17 | 使用 `std::thread`、`std::mutex`、`std::condition_variable`、`std::atomic`、`std::filesystem`、`std::ifstream/ofstream` |
| 网络 | POSIX Socket API（Linux） | `socket`、`bind`、`listen`、`accept`、`recv`、`send`、`select`、`shutdown`；`SO_REUSEADDR`、`TCP_NODELAY`、超时设置、`MSG_NOSIGNAL` 防止 `SIGPIPE` |
| 并发模型 | 固定线程池 | 主线程负责 `accept`，工作线程处理连接；有界任务队列，队列满时返回 503。默认线程数为 `max(4, CPU 核数)` 且不超过 64，可用 `--threads` 覆盖到 256 |
| HTTP 协议 | 手写 HTTP/1.0 与 HTTP/1.1 解析 | 支持 keep-alive、`HEAD`、`Expect: 100-continue`、`Content-Length`；限制请求头大小与数量；拒绝 `Transfer-Encoding: chunked` |
| 文件上传 | 手写流式 `multipart/form-data` 解析器 | 增量查找 boundary，边收边写临时文件；支持一个请求多个文件、普通表单字段、`filename` 与 RFC 5987 `filename*`；边界被拆到多个 TCP 包中也能正确处理 |
| 文件下载 | 流式文件响应 | `Content-Length`、`Content-Disposition`（ASCII 回退 + UTF-8 编码文件名）、按扩展名推断 MIME、`HEAD` 支持 |
| 文件系统 | `std::filesystem` + 临时文件/重命名 | 上传先写 `.tinyweb_tmp/`，完成后在互斥锁保护下选择唯一文件名并 `rename`；下载和列表会跳过符号链接 |
| 构建 | CMake ≥ 3.16 + Make/Ninja | 通过自定义 CMake 命令把 `web/` 资源生成为 C++ 头文件；可选构建测试目标 |
| 网页前端 | 原生 HTML5 + CSS + JavaScript（无框架） | `fetch` 获取文件列表，`XMLHttpRequest` + `FormData` 上传并显示进度，原生拖拽事件，响应式布局 |
| 网页安全 | CSP、`X-Content-Type-Options: nosniff` 等 | 页面只允许同源脚本/样式；没有内联脚本、内联样式或外部字体/CDN 依赖 |
| 测试 | CTest + C++ 核心测试 + Python 标准库端到端测试 | 核心测试覆盖分片 multipart、文件名、边界、大小限制；端到端测试覆盖 HTTP API、并发上传、路径穿越等 |

运行时不需要任何第三方 C++ 库，也没有 Node.js、数据库或 Redis 依赖。

## 项目结构

```text
.
├── CMakeLists.txt
├── README.md
├── cmake/
│   └── EmbedWeb.cmake          # 把 web/ 资源生成 C++ 头文件
├── deploy/
│   └── tinyweb.service         # systemd 示例单元
├── docs/
│   ├── screenshot-desktop.png
│   └── screenshot-mobile.png
├── src/
│   ├── main.cpp                # 命令行参数、信号处理
│   ├── server.{hpp,cpp}        # 线程池、路由、上传/下载处理
│   ├── http.{hpp,cpp}          # HTTP 请求/响应与 keep-alive 读取
│   ├── multipart.{hpp,cpp}     # 流式 multipart/form-data 解析
│   ├── net.{hpp,cpp}           # Socket 封装（POSIX；Windows 下为 Winsock）
│   └── util.{hpp,cpp}          # 字符串、URL、UTF-8、JSON、时间等工具
├── tests/
│   ├── core_test.cpp           # multipart 解析器单元测试
│   └── smoke_test.py           # 启动服务器后的端到端测试
└── web/
    ├── index.html
    ├── style.css
    ├── app.js
    └── favicon.svg
```

## 在 Linux 上构建和运行

### 依赖

- Linux（x86_64 或 arm64）
- 支持 C++17 `<filesystem>` 的编译器：GCC ≥ 9 或 Clang ≥ 10（CMake 会对 GCC < 9 给出明确错误）
- CMake ≥ 3.16
- `make` 或 `ninja`
- 可选：Python 3（仅用于运行端到端测试）

Ubuntu / Debian：

```bash
sudo apt update
sudo apt install -y build-essential cmake
```

Fedora / RHEL 系：

```bash
sudo dnf install -y gcc-c++ cmake make
```

### 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

### 运行

```bash
./build/tinyweb --root ./uploads --port 8080
```

启动后访问：

- 本机：`http://localhost:8080`
- 局域网内其他设备：`http://<这台 Linux 机器的 IP>:8080`

例如用 `ip addr` 查 IP；如果启用了防火墙，需要放行端口：

```bash
sudo ufw allow 8080/tcp
```

默认上传目录是当前目录下的 `uploads/`，第一次运行会自动创建。建议用绝对路径配置目录，例如：

```bash
./build/tinyweb --bind 0.0.0.0 --port 8080 --root /srv/tinyweb/uploads --threads 8 --max-upload-mb 1024
```

## 命令行选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `--bind ADDR` | `0.0.0.0` | 监听的 IPv4 地址。`0.0.0.0` 表示所有网卡；只想本机访问可用 `127.0.0.1` |
| `--port PORT` | `8080` | 监听端口，1–65535 |
| `--root DIR` | `./uploads` | 上传文件保存目录，自动创建。目录即文件的唯一来源 |
| `--threads N` | 自动 | 工作线程数，1–256；默认 `max(4, CPU 核数)` 且不超过 64 |
| `--max-upload-mb N` | `512` | **单个文件**大小上限（MiB），1–1048576 |
| `-h`, `--help` | | 打印帮助 |
| `--version` | | 打印版本 |

非 loopback 地址需要防火墙放行。监听 1024 以下端口通常需要 root 或 `CAP_NET_BIND_SERVICE`，一般建议直接用 8080 或让 Nginx/Caddy 反向代理。

## 接口说明

网页本身就是调用下面这些接口的，所以也可以直接用 `curl`：

### `GET /api/files`

返回文件库和上传限制。`modified` 是 Unix 秒级时间戳，列表按修改时间倒序、同时间按名称排序。

```json
{
  "files": [
    {"name": "report.pdf", "size": 12345, "modified": 1766180000}
  ],
  "totalSize": 12345,
  "maxUploadBytes": 536870912
}
```

### `POST /api/upload`

`Content-Type: multipart/form-data`，文件字段名用 `file`，并使用 `Content-Length`：

```bash
curl -F "file=@./test.bin" http://127.0.0.1:8080/api/upload
```

成功返回 `201`：

```json
{"uploaded":[{"name":"test.bin","size":1024}],"count":1}
```

网页端对多选的文件会**逐个请求上传**，因此进度和失败重试互不影响。接口本身也接受一个请求里放多个文件，但请求体总大小仍受 `Content-Length` 上限约束。服务端会预检 `Content-Length`，允许比 `--max-upload-mb` 多 1 MiB 用于容纳 multipart 头；真正超过单文件上限的文件会在解析时以 `413` 拒绝。失败时返回 JSON 错误，例如：

```json
{"error":"文件超过服务器允许的最大大小"}
```

### `GET /files/{name}` 与 `HEAD /files/{name}`

下载文件（`HEAD` 只返回响应头）。`{name}` 是 URL 编码后的 UTF-8 文件名。服务器始终返回：

- `Content-Disposition: attachment; filename="..."; filename*=UTF-8''...`
- `X-Content-Type-Options: nosniff`
- 正确的 `Content-Length`

```bash
curl -OJ "http://127.0.0.1:8080/files/test.bin"
```

### 其他

- `/` 返回网页；`/style.css`、`/app.js`、`/favicon.svg` 为页面资源。
- 没有删除、重命名接口；文件管理请直接在服务器文件系统中进行。
- 常见错误：`400` 请求/文件名/边界无效，`404` 不存在，`405` 方法不允许，`408` 读取超时，`411` 缺少 `Content-Length`，`413` 文件过大，`415` 非 multipart 上传，`417` 不支持的 `Expect`，`431` 请求头过大，`500` 磁盘/目录错误，`501` 不支持的 `Transfer-Encoding`，`503` 服务繁忙，`505` 不支持的 HTTP 版本。

## 部署为 systemd 服务

仓库里的 [`deploy/tinyweb.service`](deploy/tinyweb.service) 是一个保守的示例。假设代码在 `/opt/tinyweb`，二进制安装到 `/usr/local/bin/tinyweb`，数据放在 `/var/lib/tinyweb`：

```bash
sudo useradd --system --home /var/lib/tinyweb --shell /usr/sbin/nologin tinyweb
sudo install -d -o tinyweb -g tinyweb /var/lib/tinyweb/uploads
sudo install -m 0755 build/tinyweb /usr/local/bin/tinyweb
sudo install -m 0644 deploy/tinyweb.service /etc/systemd/system/tinyweb.service
sudo systemctl daemon-reload
sudo systemctl enable --now tinyweb
```

查看状态和日志：

```bash
systemctl status tinyweb
journalctl -u tinyweb -f
```

示例单元开启了 `ProtectSystem=strict`、`PrivateTmp` 等加固选项，只把 `/var/lib/tinyweb` 设为可写。如果你的上传目录不同，需要同步修改 `WorkingDirectory`、`ExecStart --root` 和 `ReadWritePaths`。

## 测试

`tinyweb_core` 总会注册；如果构建时找到了 Python 3，还会注册启动真实服务器的 `tinyweb_smoke`：

```bash
ctest --test-dir build --output-on-failure
```

- `tinyweb_core`：不启动服务器，直接对 multipart 解析器做单元测试。包括逐字节/任意分片输入、二进制数据中出现近似 boundary、`filename*`、路径穿越文件名、单个文件大小限制、临时文件清理等。
- `tinyweb_smoke`：启动一个真实服务器进程，走完整 HTTP 流程。包括上传/下载、Unicode 文件名、空文件、重复文件名、多文件、并发同名上传、路径穿越、错误状态码、`Expect: 100-continue` 提前拒绝超大请求、keep-alive、HEAD、临时目录清理等。

单独运行端到端测试：

```bash
python3 tests/smoke_test.py --binary ./build/tinyweb
```

关闭测试目标可以用 `-DTINYWEB_BUILD_TESTS=OFF`。

## 安全与部署注意事项

**TinyWeb 没有用户系统，也没有内置 HTTPS。** 打开页面的人都可以上传和下载文件；这里的安全边界是“可信局域网”。不要把它直接暴露到公网。如果必须跨网络访问，请放在带 TLS 和鉴权的反向代理后面：

- Nginx 的 `client_max_body_size` 默认只有 1m，必须调大（略大于 TinyWeb 的 `--max-upload-mb` 加上 multipart 开销），并配置 TLS 和 Basic Auth/OAuth 等鉴权。
- 也可以使用 Caddy，它默认自动申请 HTTPS 证书，但同样要加访问控制。
- 反向代理后面把 TinyWeb 的 `--bind` 设为 `127.0.0.1`，只让代理访问。

其他注意点：

- 不要以 root 运行服务。上传目录应当只对服务用户可写。
- 上传目录里如果有符号链接，文件列表和下载会跳过它们，不会跟随到目录外。
- 文件名最多 200 字节，必须是合法 UTF-8；路径分隔符和控制字符在接收时会被去掉或拒绝。
- 一个上传目录只运行一个 TinyWeb 实例：启动时会清空该目录下的 `.tinyweb_tmp/` 临时目录。
- HTML/JS/CSS/图片等上传文件一律以 `Content-Disposition: attachment` 下载，并带 `nosniff` 和 `Content-Security-Policy: sandbox`，不会在站点同源下内联渲染。
- 没有任何删除/重命名功能，所以不存在通过网页删除文件的风险；如果手工删除了正在下载的文件，当前下载可能中断。

## 已知限制

- 仅 IPv4，仅 HTTP/1.0 和 HTTP/1.1；不支持 HTTP/2、HTTP/3、TLS。
- 上传请求必须带 `Content-Length`；不支持 `Transfer-Encoding: chunked`。浏览器和 `curl -F` 正常使用都满足这一点。
- 下载不支持 `Range` 断点续传、ETag 或 `If-Modified-Since`。
- 没有删除、重命名、移动、新建文件夹、在线预览或打包下载。
- 只监听单进程；不是多实例/多节点分布式文件系统。
- 网页自动刷新间隔 20 秒，手动点击刷新可立即更新。关闭服务（Ctrl+C）时，正在进行的请求会完成，但处于空闲 keep-alive 的连接最多可能让退出等待约 15 秒（请求读取超时时间）。
- 未做 gzip/brotli 压缩；页面资源本身已经内嵌在二进制中，不需要额外静态目录。

## 许可

可自由用于学习、内部工具和二次开发。
