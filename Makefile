# ============================================================
# EHomeSystem Makefile
# ============================================================
# 统一环境：本地开发（本机 Go/Vite）与生产共用同一套容器基础设施
# （docker-compose.yml：postgres）。无独立 dev 栈。
#
# Usage:
#   make up             - 确保统一基础设施运行 + 启动本机前后端（默认目标）
#   make dev            - make up 的别名（历史兼容）
#   make down           - 停止本机前后端（统一基础设施保持运行，手动 docker compose down 停止）
#   make restart        - 重启本机前后端（基础设施不动）
#   make infra          - 确保统一基础设施（PG）运行
#   make infra-down     - 停止统一基础设施
#   make auth-bootstrap - 初始化统一数据库并生成管理员设置凭据
#   make backend        - 仅启动本机后端（连统一基础设施）
#   make frontend       - 仅启动本机前端
#   make e2e            - 运行 Playwright E2E 测试
#   make test           - 运行全部测试 (backend + frontend)
#   make test-backend   - 运行 Go 后端单元测试 (SQLite)
#   make test-frontend  - 运行前端 vitest 单元测试
#   make test-integration - 运行 Go 后端集成测试 (统一 PostgreSQL ehome_test)
#   make test-coverage  - 运行全部测试并生成覆盖率报告
#   make lint-backend   - Go vet 静态检查
#   make lint-frontend  - 前端 TypeScript 类型检查
#   make lint           - 运行全部 lint
#   make status         - 查看服务状态
#   make logs           - 查看后端日志 (LOGS=frontend 查看前端)
#   make backup         - PostgreSQL 备份（pg_dump custom + TOC 自校验，产物在 backups/）
#   make restore        - 恢复到指定库（DUMP=<文件> DB=<库名>；生产库需 FORCE=1）
#   make clean          - 停止本机前后端并清理日志（不删统一基础设施/数据卷）
#   make docs-audit     - 文档「声称-实现」对账：分类器自校准 + 候选数（非门禁，理由见脚本头部）
#   make verify-image   - 验证 GHCR 已发布镜像（需 docker pull + 起栈；不进 CI）
#   make release-notes-check - 校验 deploy/release.json 的 notes schema（构建期门禁，不联网）
#   make verify-release - 对账运行中服务的 commit 与发布清单（BASE_URL 可覆盖）
#   make blackbox       - 部署黑盒验证 Q1–Q7 + S1（独占 project ehome-bb / 端口 18080；不进 CI）
#   make fw-version     - 打印解析出的固件版本 + 来源（FW_VERSION > git tag > VERSION 文件）
#   make fw-package     - 编译+门禁+打包+自检，产出 dist/<ver>/<profile>/*.ehfw（PROFILE=c6-n8）
#   make fw-all         - 6 档位全跑，产出 dist/<version>/ 与排序后的 SHA256SUMS
#   make fw-verify      - 离线校验任意 .ehfw（PKG=<path>，规则与服务端一致）
#
# 说明：
#   - 统一基础设施 = docker-compose.yml 的 postgres，与生产共用。
#     生产数据卷（ehome-pgdata 等）不受 make down/clean 影响。
#   - 生产 web 服务（ehome）由 docker compose 直接管理，不受本 Makefile 控制。
#   - 本地开发端口：前端 :5174（代理 /api、/ws → API_PORT）；
#     API 默认走 :8080 的 ehome-web 容器（真正收设备数据的实例）；
#     本机 Go 后端（BACKEND_PORT，默认 8090）仅在需要调试后端时启用。
#     统一基础设施主机端口：PG :5432（仅绑定 127.0.0.1）。
# ============================================================

.DEFAULT_GOAL := up

# ---- 端口配置 (可覆盖) ----
POSTGRES_USER   ?= ehome
POSTGRES_PASSWORD ?= ehome123
POSTGRES_DB     ?= ehome

# API_PORT = 开发前端代理指向的后端。默认 8080，由 ehome-web 容器提供
# （该容器同时托管前端 SPA 与后端 API，也是真正在收设备数据的实例）。
#
# ⚠️ 历史上这里默认 8082，但 8082 已被**无关项目** digital-family-tree 的
# 容器占用（0.0.0.0:8082->8082）。若前端代理指过去，REST 会返回该项目的
# 404 方言、WebSocket 永远握手失败，界面表现是「一直显示离线」——
# 且因为端口确实有服务在监听，故障是**静默**的。故默认改为 8080。
API_PORT        ?= 8080

# 发布对账目标（make verify-release）：默认对账本机 API 端口。
RELEASE_BASE_URL ?= http://127.0.0.1:$(API_PORT)

# 仅当确实需要跑「本机 Go 后端」（例如调试后端改动）时才用到。
# 刻意避开 API_PORT：8080 归容器所有，本地再绑会抢端口。
# ⚠️ 3.0 起设备经 TLS 直连后端（默认 TLS 1.3 PSK，兼容 tls/mtls）；本地后端与容器**不能同时**绑定同一设备端口，
# 否则后者启动失败（端口占用）。调试后端时请先停掉容器。
BACKEND_PORT    ?= 8090
FRONTEND_PORT   ?= 5174

# ---- OTA external host (ESP32 reaches backend here, not localhost) ----
# Auto-detect the IP that external devices can reach; override with EHOME_EXTERNAL_HOST=ip:port
# 设备下载 OTA 固件走的是 API_PORT（8080 容器），不是本机 Go 后端的 BACKEND_PORT。
_WSL_IP := $(shell ip route get 1 2>/dev/null | awk '{print $$7; exit}')
ifeq ($(EHOME_EXTERNAL_HOST),)
  ifneq ($(_WSL_IP),)
    EHOME_EXTERNAL_HOST := $(_WSL_IP):$(API_PORT)
  else
    EHOME_EXTERNAL_HOST := localhost:$(API_PORT)
  endif
endif

# ---- 路径 ----
ROOT     := $(shell pwd)
BACKEND  := $(ROOT)/backend
FRONTEND := $(ROOT)/frontend-shared
LOG_DIR  := $(ROOT)/.logs

# 统一基础设施 Compose：与生产共用 docker-compose.yml（只操作 postgres）
COMPOSE := docker compose -f $(ROOT)/docker-compose.yml

# 按端口杀进程（可靠，不依赖 PID 文件）
define kill_port
	@lsof -ti :$(1) 2>/dev/null | xargs -r kill 2>/dev/null; \
	lsof -ti :$(1) 2>/dev/null | xargs -r kill -9 2>/dev/null
endef

# 校验 API_PORT 上跑的确实是 EHomeSystem 后端。
#
# 为什么必须显式校验：端口上有**任何**服务在监听时，前端代理都不会报错 ——
# REST 会拿到对方的 404 方言、WebSocket 永远握手失败，界面只表现为
# 「一直显示离线」。故障是静默的，所以这里主动识别并中止。
#
# 判据用 /ping：EHome 后端返回 {"status":"ok","drivers":[...]}，
# 且该路径在无关项目上返回其自身的错误方言（实测 digital-family-tree 返回
# {"code":40401,...}），足以区分。
define require_ehome_backend
	@body=$$(curl -s -m 5 http://127.0.0.1:$(1)/ping 2>/dev/null); \
	if ! printf '%s' "$$body" | grep -q '"status":"ok"'; then \
		echo "❌ 端口 $(1) 上没有 EHomeSystem 后端（/ping 未返回 status:ok）。"; \
		echo "   实际返回: $${body:-<空/连接失败>}"; \
		echo "   若该端口被其它项目占用，请用 API_PORT=<其它端口> 覆盖，"; \
		echo "   或先 'docker compose up -d ehome' 起 ehome-web 容器。"; \
		exit 1; \
	fi; \
	echo "    API backend on :$(1) ✓ (EHome /ping ok)"
endef

# ---- 覆盖率阈值 (当前基线，逐步提高) ----
BACKEND_COVERAGE_THRESHOLD  ?= 35
FRONTEND_COVERAGE_THRESHOLD ?= 25

.PHONY: dev up down restart infra infra-down auth-bootstrap backend frontend e2e \
        test test-backend test-frontend test-integration test-coverage test-scenarios \
        lint lint-backend lint-frontend \
        test-infra test-infra-down \
        status logs backup restore clean help \
        docs-audit verify-image blackbox release-notes-check verify-release \
        fw-version fw-package fw-all fw-verify

# ---- 一键启动统一环境 ----
dev: up ## 启动统一环境（历史兼容别名）

up: infra auth-bootstrap ## 确保基础设施运行 + 启动本机前后端
	@mkdir -p $(LOG_DIR)
	$(call require_ehome_backend,$(API_PORT))
	@echo "==> Starting local backend (port $(BACKEND_PORT), unified infra)..."
	@cd $(BACKEND) && \
		EHOME_SERVER_ADDR=:$(BACKEND_PORT) \
		EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=$(POSTGRES_DB) \
		EHOME_EXTERNAL_HOST=$(EHOME_EXTERNAL_HOST) \
		EHOME_ENV=development \
		EHOME_JWT_SECRET=ehome-dev-jwt-secret-not-for-production \
		EHOME_ALLOWED_ORIGINS=* \
		LOG_LEVEL=debug \
		GIN_MODE=debug \
		nohup go run ./cmd/server/ > $(LOG_DIR)/backend.log 2>&1 &
	@echo "==> Starting local frontend (port $(FRONTEND_PORT))..."
	@cd $(FRONTEND) && \
		VITE_API_TARGET=http://localhost:$(API_PORT) \
		nohup pnpm dev --port $(FRONTEND_PORT) --strictPort > $(LOG_DIR)/frontend.log 2>&1 &
	@echo "==> Waiting for services..."
	@for i in 1 2 3 4 5 6 7 8 9 10; do \
		b=0; f=0; \
		lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1 && b=1; \
		lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1 && f=1; \
		[ "$$b" = "1" ] && [ "$$f" = "1" ] && break; \
		sleep 2; \
	done
	@if lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1; then \
		echo "    Backend(local): http://localhost:$(BACKEND_PORT) ✓"; \
	else echo "    Backend(local): FAILED — check $(LOG_DIR)/backend.log"; fi
	@if lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1; then \
		echo "    Frontend: http://localhost:$(FRONTEND_PORT) ✓ (API 代理 → :$(API_PORT))"; \
	else echo "    Frontend: FAILED — check $(LOG_DIR)/frontend.log"; fi
	@echo "    Postgres: 127.0.0.1:5432 (统一基础设施)"
	@echo "    (MQTT/EMQX 已于 2026-10-08 移除；设备经 TLS 直连，默认 PSK)"

# ---- 首次运行认证引导 ----
auth-bootstrap: ## 初始化统一数据库并生成一次性管理员设置凭据
	@echo "==> Checking first-run authentication..."
	@cd $(BACKEND) && \
		if EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=$(POSTGRES_DB) \
		go run ./cmd/ehomectl auth bootstrap-database >/dev/null 2>&1; then \
			echo "    Empty database bootstrapped."; \
		fi
	@cd $(BACKEND) && \
		if credential=$$(EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=$(POSTGRES_DB) \
		go run ./cmd/ehomectl auth create-initialization-token 2>/dev/null); then \
			echo "    First-run setup: http://localhost:$(FRONTEND_PORT)/login"; \
			echo "    Initialization credential (valid for 10 minutes):"; \
			echo "    $$credential"; \
			echo "    Paste this credential into the setup screen."; \
		else \
			echo "    Authentication already initialized or requires migration."; \
		fi

# ---- 停止本机前后端 ----
down: ## 停止本机前后端（统一基础设施保持运行）
	@echo "==> Stopping local backend (port $(BACKEND_PORT))..."
	$(call kill_port,$(BACKEND_PORT))
	@echo "==> Stopping local frontend (port $(FRONTEND_PORT))..."
	$(call kill_port,$(FRONTEND_PORT))
	@echo "==> Local services stopped (unified infra still running: docker compose ps)"

# ---- 重启本机前后端（基础设施不动） ----
restart: auth-bootstrap ## 重启本机前后端
	@echo "==> Stopping local services..."
	$(call kill_port,$(BACKEND_PORT))
	$(call kill_port,$(FRONTEND_PORT))
	@sleep 1
	@mkdir -p $(LOG_DIR)
	@echo "==> Starting local backend..."
	@cd $(BACKEND) && \
		EHOME_SERVER_ADDR=:$(BACKEND_PORT) \
		EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=$(POSTGRES_DB) \
		EHOME_EXTERNAL_HOST=$(EHOME_EXTERNAL_HOST) \
		EHOME_ENV=development \
		EHOME_JWT_SECRET=ehome-dev-jwt-secret-not-for-production \
		EHOME_ALLOWED_ORIGINS=* \
		LOG_LEVEL=debug \
		GIN_MODE=debug \
		nohup go run ./cmd/server/ > $(LOG_DIR)/backend.log 2>&1 &
	@echo "==> Starting local frontend..."
	@cd $(FRONTEND) && \
		VITE_API_TARGET=http://localhost:$(API_PORT) \
		nohup pnpm dev --port $(FRONTEND_PORT) --strictPort > $(LOG_DIR)/frontend.log 2>&1 &
	@echo "==> Waiting for services..."
	@for i in 1 2 3 4 5 6 7 8 9 10; do \
		b=0; f=0; \
		lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1 && b=1; \
		lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1 && f=1; \
		[ "$$b" = "1" ] && [ "$$f" = "1" ] && break; \
		sleep 2; \
	done
	@echo "==> Restarted!"

# ---- 统一基础设施 ----
infra: ## 确保统一基础设施 (PG) 运行
	@echo "==> Ensuring unified infrastructure running (docker-compose.yml)..."
	@$(COMPOSE) up -d --wait postgres
	@$(COMPOSE) exec -T postgres psql -U $(POSTGRES_USER) -d postgres -tAc \
		"SELECT 1 FROM pg_database WHERE datname = 'ehome_test'" | grep -q 1 || \
		$(COMPOSE) exec -T postgres createdb -U $(POSTGRES_USER) ehome_test
	@echo "==> Unified infrastructure ready (PG:5432)"

infra-down: ## 停止统一基础设施
	@echo "==> Stopping unified infrastructure..."
	@$(COMPOSE) down --remove-orphans

# ---- 单独启动 ----
backend: auth-bootstrap ## 仅启动本机后端（连统一基础设施）
	@mkdir -p $(LOG_DIR)
	$(call kill_port,$(BACKEND_PORT))
	@cd $(BACKEND) && \
		EHOME_SERVER_ADDR=:$(BACKEND_PORT) \
		EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=$(POSTGRES_DB) \
		EHOME_EXTERNAL_HOST=$(EHOME_EXTERNAL_HOST) \
		EHOME_ENV=development \
		EHOME_JWT_SECRET=ehome-dev-jwt-secret-not-for-production \
		EHOME_ALLOWED_ORIGINS=* \
		LOG_LEVEL=debug \
		GIN_MODE=debug \
		nohup go run ./cmd/server/ > $(LOG_DIR)/backend.log 2>&1 &
	@for i in 1 2 3 4 5 6 7 8 9 10; do \
		lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1 && break; \
		sleep 2; \
	done
	@if lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1; then \
		echo "==> Backend started (http://localhost:$(BACKEND_PORT)) ✓"; \
	else echo "==> Backend FAILED — check $(LOG_DIR)/backend.log"; fi

frontend: ## 仅启动本机前端
	@mkdir -p $(LOG_DIR)
	$(call require_ehome_backend,$(API_PORT))
	$(call kill_port,$(FRONTEND_PORT))
	@cd $(FRONTEND) && \
		VITE_API_TARGET=http://localhost:$(API_PORT) \
		nohup pnpm dev --port $(FRONTEND_PORT) --strictPort > $(LOG_DIR)/frontend.log 2>&1 &
	@for i in 1 2 3 4 5 6 7 8 9 10; do \
		lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1 && break; \
		sleep 2; \
	done
	@if lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1; then \
		echo "==> Frontend started (http://localhost:$(FRONTEND_PORT)) ✓"; \
	else echo "==> Frontend FAILED — check $(LOG_DIR)/frontend.log"; fi

# ---- 测试 ----
test: test-backend test-frontend ## 运行全部测试 (backend + frontend)

test-backend: ## 运行 Go 后端单元测试 (SQLite, 带覆盖率)
	@echo "==> Running Go unit tests (SQLite)..."
	@cd $(BACKEND) && go test -race -count=1 -coverprofile=coverage.out -covermode=atomic ./...
	@cd $(BACKEND) && go tool cover -func=coverage.out | tail -1
	@COV=$$(cd $(BACKEND) && go tool cover -func=coverage.out | grep total | awk '{print $$3}' | sed 's/%//') && \
		echo "    Coverage: $${COV}% (threshold: $(BACKEND_COVERAGE_THRESHOLD)%)" && \
		if [ "$$(echo "$$COV < $(BACKEND_COVERAGE_THRESHOLD)" | bc -l)" -eq 1 ]; then \
			echo "❌ Coverage $${COV}% below $(BACKEND_COVERAGE_THRESHOLD)% threshold!"; exit 1; \
		else echo "✅ Coverage gate passed"; fi

test-frontend: ## 运行前端 vitest 单元测试 (带覆盖率)
	@echo "==> Running frontend unit tests..."
	@cd $(FRONTEND) && pnpm test:coverage
	@echo "    Coverage report: $(FRONTEND)/coverage/index.html"

test-integration: infra ## 使用统一 PostgreSQL 的 ehome_test 数据库运行集成测试
	@echo "==> Running Go integration tests (PostgreSQL)..."
	@cd $(BACKEND) && EHOME_TEST_DB=postgres \
		EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		EHOME_DB_NAME=ehome_test \
		go test -race -count=1 -tags=integration ./...
	@echo "✅ Integration tests passed"

# 场景仿真验证（设计 docs/设计/场景仿真验证框架.md §8）：
# 真实组合根子进程 + 真实 PG（ehome_sim_*）。
# ⚠ 2026-10-11：EMQX 已移除 —— 该目标的 TestScenarios 已作废（Skip），
# 现在只跑结构性门禁（TestCatalogGate 等）。
# SCENARIO=SIM-DS 只跑某个域（-run 过滤）；不带则全量。
SCENARIO ?=
test-scenarios: ## 运行场景仿真验证（需 make infra）
	@echo "==> Running simulation gates (real PG; TestScenarios 已作废/Skip)..."
	@cd $(BACKEND) && EHOME_DB_HOST=127.0.0.1 \
		EHOME_DB_PORT=5432 \
		EHOME_DB_USER=$(POSTGRES_USER) \
		EHOME_DB_PASSWORD=$(POSTGRES_PASSWORD) \
		go test -tags=simulation -count=1 -timeout=30m -v \
		-run "$(if $(SCENARIO),TestScenarios/$(SCENARIO),TestCatalogGate|TestSimulationDriverTypes)" ./simulation/...
	@echo "✅ Simulation gates passed"

test-coverage: ## 运行全部测试并生成覆盖率报告
	@echo "==> Running all tests with coverage..."
	@$(MAKE) test-backend
	@$(MAKE) test-frontend
	@echo ""
	@echo "==> Coverage reports:"
	@echo "    Backend:  $(BACKEND)/coverage.out (go tool cover -html=coverage.out)"
	@echo "    Frontend: $(FRONTEND)/coverage/index.html"

# 测试与本地开发共用同一套统一基础设施；保留旧目标名作为兼容别名。
test-infra: infra ## 确保统一基础设施已启动

test-infra-down: infra-down ## 停止统一基础设施

# ---- Lint ----
lint: lint-backend lint-frontend ## 运行全部 lint

lint-backend: ## Go vet 静态检查 + 临时探针门禁
	@echo "==> Checking for temp probe files..."
	@bad=$$(find $(BACKEND) -name 'zz_*_test.go' -o -name 'zz_tmp*' -o -name '*.mutbak' 2>/dev/null); \
	if [ -n "$$bad" ]; then \
		echo "❌ 临时探针/变异备份文件不得进 backend/（会让整个包测试编译失败）:"; \
		echo "$$bad" | sed 's/^/     /'; \
		echo "   请移到 .tmp-probe/ 或删除"; \
		exit 1; \
	fi
	@echo "✅ no temp probe files"
	@echo "==> Running go vet..."
	@cd $(BACKEND) && go vet ./...
	@echo "✅ go vet passed"

lint-frontend: ## 前端 TypeScript 类型检查
	@echo "==> Running TypeScript type check..."
	@cd $(FRONTEND) && pnpm typecheck
	@echo "✅ TypeScript passed"

# ---- 构建产物 CSS 门禁 ----
# 为什么单独一条 target 且**必须跑构建**：有一类缺陷在 dev 下完全不可见、只在生产暴露。
# 实证（2026-09-29）：`--el-mask-color: rgba(0,0,0,0.7)` 硬编码在 :root，
# 亮色主题下产生「页面切换黑遮罩」；而 dev 下 element-plus 的样式后加载会覆盖该变量，
# 任何基于 dev server 的验收都测不出来 —— 只能读 dist 产物。
# 另一层原因：CSS 压缩器会把 rgba(0,0,0,0.7) 压成 #000000b3（8 位 hex），
# 源码层断言与产物层形态不同，必须按产物判据复查（该门禁首版就因只匹配 rgba 写法而漏检）。
frontend-dist-gate: ## 生产构建产物 CSS 门禁（构建 + 关键规则存活 + 禁用回归值）
	@echo "==> Building frontend dist..."
	@cd $(FRONTEND) && pnpm build
	@echo "==> Checking dist CSS survival + forbidden values..."
	@cd $(FRONTEND) && node tools/css-survival-check.mjs
	@echo "✅ dist CSS gate passed"

# ---- E2E 测试 ----
e2e: ## Run Playwright E2E tests (run make up first)
	@if ! lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1; then \
		echo "❌ Frontend is not running on port $(FRONTEND_PORT). Run 'make up' first."; \
		exit 1; \
	fi
	@echo "==> Running Playwright E2E tests against http://localhost:$(FRONTEND_PORT)..."
	@cd $(FRONTEND) && npx playwright test

# ---- 文档 / 部署验证（人工触发的「一键跑法」）----
# 说明：下面三个目标**故意不进 CI** ——
#   * docs-audit  ：只有 --selftest 适合进门禁（见 tools/docs/claims-audit.sh 头部论证）；
#                   扫描模式总是退出 0，只打印候选数供人工复核。
#   * verify-image：需要 docker pull + 起独立 compose 栈（GHCR 已发布镜像）。
#   * blackbox    ：需要独占 project 名 ehome-bb 与端口 18080，只能串行跑。
docs-audit: ## 文档「声称-实现」对账：分类器自校准（门禁级）+ 候选数（信息级）
	@echo "==> claims-audit classifier selftest (exit!=0 表示分类器坏了)..."
	@bash $(ROOT)/tools/docs/claims-audit.sh --selftest
	@echo "==> Scan mode (信息级，总是退出 0；清单需人工复核)..."
	@bash $(ROOT)/tools/docs/claims-audit.sh | grep -E '^总命中' || true
	@echo "    完整清单：bash tools/docs/claims-audit.sh"

verify-image: ## 验证 GHCR 已发布镜像（需 docker pull + 起栈；不进 CI）
	@echo "==> Verifying published image (ghcr.io/lstions/ehome; project ehome-ghcr, port 18090)..."
	@bash $(ROOT)/deploy/ghcr/verify-published-image.sh

# ---- 发布身份（方案 M2 T2.9 / §6.5）---------------------------------------
# 两者都只是**薄封装**：判定逻辑唯一实现在 scripts/verify-release.sh，
# Makefile 在这里多写一条规则就会变成第二份真源。
release-notes-check: ## 校验 deploy/release.json 的 notes schema（构建期门禁，不联网）
	@bash $(ROOT)/scripts/verify-release.sh --notes-only

verify-release: ## 对账运行中服务的 commit 与发布清单（BASE_URL=... 可覆盖）
	@bash $(ROOT)/scripts/verify-release.sh --base-url "$(RELEASE_BASE_URL)"

blackbox: ## 部署黑盒验证 Q1–Q7 + S1（独占 project ehome-bb / 端口 18080；不进 CI）
	@echo "==> Running deployment blackbox (exclusive project ehome-bb, port 18080)..."
	@bash $(ROOT)/deploy/blackbox/run.sh

# ---- 状态 ----
status: ## 查看服务状态
	@echo "==> Unified infrastructure (docker-compose.yml postgres):"
	@$(COMPOSE) ps postgres
	@echo ""
	@echo "==> Local services:"
	@if lsof -ti :$(BACKEND_PORT) >/dev/null 2>&1; then \
		echo "  backend  running (http://localhost:$(BACKEND_PORT))"; \
	else echo "  backend  stopped"; fi
	@if lsof -ti :$(FRONTEND_PORT) >/dev/null 2>&1; then \
		echo "  frontend running (http://localhost:$(FRONTEND_PORT))"; \
	else echo "  frontend stopped"; fi

# ---- 日志 ----
logs: ## 查看后端日志 (LOGS=frontend 查看前端)
	@tail -f $(LOG_DIR)/$(or $(LOGS),backend).log

# ---- 数据库备份/恢复（scripts/backup_pg.sh、scripts/restore_pg.sh）----
backup: ## PostgreSQL 备份（BACKUP_DIR=./backups BACKUP_KEEP=7 可调）
	@COMPOSE_FILE=$(ROOT)/docker-compose.yml \
		POSTGRES_USER=$(POSTGRES_USER) POSTGRES_DB=$(POSTGRES_DB) \
		bash $(ROOT)/scripts/backup_pg.sh

DUMP ?=
DB   ?=
RESTORE_FLAGS := $(if $(filter 1 true yes,$(FORCE)),--force,) $(if $(filter 1 true yes,$(DROP)),--drop,)
restore: ## 恢复：make restore DUMP=backups/xxx.dump DB=临时库（生产库需 FORCE=1）
	@if [ -z "$(DUMP)" ] || [ -z "$(DB)" ]; then \
		echo "用法: make restore DUMP=<dump文件> DB=<目标库> [DROP=1] [FORCE=1]"; \
		echo "  演练请指定临时库名（如 DB=ehome_restore_drill），恢复进 $(POSTGRES_DB) 需 FORCE=1"; \
		exit 1; \
	fi
	@COMPOSE_FILE=$(ROOT)/docker-compose.yml \
		POSTGRES_USER=$(POSTGRES_USER) POSTGRES_DB=$(POSTGRES_DB) \
		bash $(ROOT)/scripts/restore_pg.sh "$(DUMP)" "$(DB)" $(RESTORE_FLAGS)

# ---- 清理 ----
clean: ## 停止本机前后端并清理日志（不删除统一基础设施/数据卷）
	@echo "==> Stopping local backend/frontend and removing .logs..."
	$(call kill_port,$(BACKEND_PORT))
	$(call kill_port,$(FRONTEND_PORT))
	rm -rf $(ROOT)/.logs
	@echo "==> Cleaned up. (Unified infra & production data untouched; stop via 'make infra-down')"

# ---- 固件包（ESP32；规格 docs/计划/固件单文件包与构建打包规范-2026-11-19.md §7.9）----
#
# 版本单一真源：FW_VERSION > exact git tag fw-v* > VERSION 文件（仓库根）> 失败。
# 一次发版的顺序：make fw-version → make fw-package PROFILE=<档位>（逐个）或 make fw-all
# → make fw-verify PKG=<包> → 每个档位上传 1 个 .ehfw。
FW_DIR := $(ROOT)/esp32-collector

fw-version: ## 打印解析出的固件版本 + 来源（FW_VERSION > git tag > VERSION 文件）
	@bash $(FW_DIR)/build_firmware.sh --version

fw-package: ## 编译+门禁+打包+自检+落 dist（PROFILE=<档位> 必填）
	@if [ -z "$(PROFILE)" ]; then \
		echo "用法: make fw-package PROFILE=<档位>"; \
		echo "  档位: c6-n8 c6-n16 s3-n8 s3-n16 s3p-n8 s3p-n16"; \
		echo "  例:   FW_VERSION=2.9.0 make fw-package PROFILE=c6-n8"; \
		exit 1; \
	fi
	@bash $(FW_DIR)/build_firmware.sh "$(PROFILE)"

fw-all: ## 6 档位全跑（25–40 分钟），产出 dist/<version>/ 与排序后的 SHA256SUMS
	@bash $(FW_DIR)/build_firmware.sh all

fw-verify: ## 离线校验任意 .ehfw（PKG=<path>，规则与服务端一致）
	@if [ -z "$(PKG)" ]; then \
		echo "用法: make fw-verify PKG=dist/2.9.0/c6-n8/ehome_collector-2.9.0-c6-n8.ehfw"; \
		exit 1; \
	fi
	@python3 $(FW_DIR)/tools/pack_firmware.py --verify "$(PKG)"

# ---- Help ----
help: ## Show this help
	@awk 'BEGIN {FS = ":.*## "}; /^[a-zA-Z0-9_-]+:.*## / {printf "  \033[36m%-16s\033[0m %s\n", $$1, $$2}' $(MAKEFILE_LIST)
