# 主动标签采集器（C）

不等用户回传，直接从站点公开接口批量抓「作品 → 原始标签」，交给 Cloudflare Worker 落库。

## 编译

```sh
cd tools
make          # 需要 libcurl libssl libcjson libsqlite3 zlib 开发包
```

## 运行

```sh
# 指定主机（主机清单抽风时）
./harvest --host https://www.cdngwc.net

# 抓最新列表前 50 页（每页 80 个），不限量，边抓边每 2000 个作品打一个包并上传
./harvest --pages 50 --pack-size 2000

# 只抓 300 个（调试用）
./harvest --limit 300

# 按热门标签补量
./harvest --tags 巨乳,人妻 --tag-pages 2

# 只把本地库里待打包的数据打包上传，不联网抓
./harvest --pack-only

# 只留本地不发 Worker
./harvest --no-upload
```

默认行为：**速度 2 个作品/秒（全局节流，workers 再多也不会超），总量不封顶**，
打包到 `/sdcard/Download/JMNeXt-harvest/packs/<日期>/<sha256>.jsonl.gz`（`--out` 可改）后 POST 到
`https://jmnext-tag-inbox.jmnext-tagdata.workers.dev/v1/upload`。

## 为什么要限速 2/秒

站点是别人的基础设施，爬太快既容易触发风控也不体面。`throttle_wait()` 里
全局锁 + 500ms 间隔，所有请求（列表 + 详情）合计不超过 2 次/秒。

## 进度与重试

- 终端里是单行进度条：`[####----]  42/ 80  新增 39  失败 2  1.9 个/秒`；重定向到文件时退化成每 20 个一行
- 启动先做健康检查，跳过 500 的死主机
- 单批请求失败会换主机补 2 轮，避免一页丢一半

## 私有元数据（作者/原作/角色/系列）

默认会在 `packs/<日期>/meta.jsonl` 追加一份作品元数据：

```json
{"aid":"593469","author":["須河篤志"],"works":[],"actors":[],
 "series":[{"id":"593469","name":""}],"name":"…","tags":[…],"fetched_at":…}
```

- **只在本机**：不进 Worker、不进公开标签库、App 没有入口，因此不存在「可修改」的面
- `--no-meta` 可关闭；`--backfill <inbox目录>` 可以给已经拉下来的旧包补元数据
- 用户要求这些字段「一个都不能缺」，所以默认开启

## 数据形态

```json
{"aid":"251031","tags":["青年漫","非H","重口","病嬌","中文"]}
```

和 App 端上传的包完全一致，后续入库/去重流程不需要区分来源。

## 定时

仓库里的 `.github/workflows/harvest.yml` 每天跑一次（UTC 20:17 = 北京时间 04:17），
45 分钟预算，约 3000 个作品。也可以放在自己机器上：

```cron
17 4 * * * cd /path/to/jmnext-tagdb/tools && ./harvest --pages 50 --pack-size 2000 --minutes 45
```

## 断点

SQLite（默认 `tools/harvest.sqlite3`）记三张表：`works`（已抓）、`pending`（待打包）、
`meta`（latest 分页游标）。中断后重跑会从上次的页继续。
