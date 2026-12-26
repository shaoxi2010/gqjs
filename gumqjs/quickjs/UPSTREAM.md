# Upstream Provenance: quickjs-ng

本目录包含 **100% 未修改** 的上游 `quickjs-ng` 核心引擎源码（**零本地补丁**）。

- **Upstream**: https://github.com/quickjs-ng/quickjs
- **Version**: `v0.9.0` (`refs/tags/v0.9.0`: `670492dd342dace0bb7bd6fbfbde8f0bc5651224`)
- **License**: MIT (见本目录 `LICENSE`)
- **Local patches**: **None** — 所有对 `quickjs-ng` 的行为与 API 适配统一放在 `gumqjs/core/` 与 `gumqjs/runtime/` 中，禁止直接修改本目录下的上游源码文件。

## 收录范围

仅保留嵌入引擎必需的 17 个文件（5 个 `.c`、11 个 `.h`、`LICENSE`），未引入 `quickjs-libc.*`、`qjs.c`、`qjsc.c`、构建脚本及上游测试。

## 上游文件校验和（SHA-256）

在 `gumqjs/quickjs/` 目录下可用 `sha256sum` 核对文件与上游 `v0.9.0` 一致：

```text
98de27cc1e8c21a61cb242021aeb5b3711d694fab59fd75ad5b84c36b2c86b7e  LICENSE
4f883fbf810458439cd219a6ad97c73fb2c36ea2591b7aae3ea0c0978515231e  cutils.c
54ad20da0d2aad980985a807dac28ec9fe081f20b5e8d06b1ea80a4ff4dc3738  cutils.h
b99b70f92807db4ac74ecb285f07a909bb5c2288112f85eb3c33ff39f2d84933  libbf.c
4d41b778efb8c4a6ec622cdf77edd0fdd2a5146551e5d387c9c3839930296058  libbf.h
c5ee518885eb6e720537b6df5565ddc2bcaadbda512f3fc072adc96fb24a7648  libregexp-opcode.h
5e83716e7e19cb514ece3b8121c1e56be33418dfa7aa4c933b27fcdad9d6dae0  libregexp.c
1b8a2fd731404c1e0b902dd014a2897a821a7a6dc93f4439f3373d3bc09263e7  libregexp.h
edf404e2092c680b6bc88835db79a5834f688be6b6c5d1c1b91da9ecf29deba9  libunicode-table.h
97eb7dff52a8984e68636b103e0f0238b889931681b8beb9e7b152a5a1633a02  libunicode.c
70f9f38b1cd10186d22e30d5f604465f4747662701f3310e089e5749060f4d4f  libunicode.h
cb6e24e8ee54bccdd66234fe54cd702d1160b9841db2b9b9adeb5003afe301d5  list.h
e68614dc55e20dd92511cc294fe072a67a8afc385fdd25ea59d0454fd92672bc  quickjs-atom.h
29883c742a5c512278fce54d19b1b9af949006e1d7dfc9ffa2e0946b184d8c5c  quickjs-c-atomics.h
952abc8d39a2da8e2c390145e929ef747561633d72315e82dd16c72b9f7493de  quickjs-opcode.h
27c4c5161c324ad3646dcbbca7e49feab68c9830514f66173bb2f86304693641  quickjs.c
3eb12826467f3710dca5b23e819afbf8b636b6eb285785215c7986fa96be38c3  quickjs.h
```

## 升级说明

1. 从目标 `quickjs-ng` tag 直接覆盖上述 17 个文件（如新版拆出新核心文件如 `dtoa.c`，同步更新 `meson.build`）。
2. 检查 `quickjs.c` 中的 `BC_VERSION` 是否变化，若变化则同步更新 `gumqjs/core/gumqjsbackend.c` 中的 `GUM_QUICKJS_BYTECODE_MAGIC`。
3. 更新本文档中的版本号、tag commit 与 SHA-256 列表，并跑通 `meson test`。
