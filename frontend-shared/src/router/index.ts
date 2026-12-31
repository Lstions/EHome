import { createRouter, createWebHistory, type RouteRecordRaw } from 'vue-router'
import { useUserStore } from '@/stores/user'
import { useWebSocketStore } from '@/stores/websocket'

import { loadEdgeDeviceList, loadNodeList } from './routeLoaders'
import { useRouteProgress } from '@/stores/routeProgress'
import { isModuleLoadFailure, useAppUpdateStore } from '@/stores/appUpdate'

declare module 'vue-router' {
  interface RouteMeta {
    requiresAuth?: boolean
    title?: string
    icon?: string

    hiddenInMenu?: boolean
    hidden?: boolean
  }
}

const routes: RouteRecordRaw[] = [
  {
    path: '/login',
    name: 'Login',
    component: () => import('@/views/auth/Login.vue'),
    meta: { requiresAuth: false },
  },
  {
    path: '/',
    component: () => import('@/views/layout/MainLayout.vue'),
    meta: { requiresAuth: true },
    children: [
      {
        path: '',
        redirect: '/dashboard',
      },
      {
        path: 'dashboard',
        name: 'Dashboard',
        component: () => import('@/views/dashboard/Dashboard.vue'),
        meta: { title: '仪表盘', icon: 'Odometer' },
      },
      {
        path: 'node',
        name: 'NodeList',
        component: loadNodeList,
        meta: { title: '节点', icon: 'Connection' },
      },
      {
        path: 'node/:id',
        name: 'NodeDetail',
        component: () => import('@/views/node/NodeOverview.vue'),
        meta: { title: '节点详情', hidden: true },
      },
      {
        path: 'node/:id/overview',
        name: 'NodeOverview',
        component: () => import('@/views/node/NodeOverview.vue'),
        meta: { title: '节点总览', hidden: true },
      },
      {
        // 蓝牙本地管理（方案 v0.2 §6 / §9.3）：手机/桌面浏览器通过 Web Bluetooth
        // 直连设备，不依赖设备到后端的设备链路。:id 为节点标识（node_id 或数字 id），
        // 用于向后端换取 BLE 鉴权密钥（GET /api/v1/nodes/:nodeId/ble-auth-key）。
        // 不进侧栏菜单：它是“设备在身边”时的本地恢复入口，由节点相关页面/文档直达。
        path: 'node/:id/ble',
        name: 'NodeBleManage',
        component: () => import('@/views/device-ble/BluetoothManage.vue'),
        meta: { title: '蓝牙本地管理', hidden: true },
      },
      {
        path: 'channel',
        name: 'ChannelList',
        component: () => import('@/views/channel/ChannelList.vue'),
        meta: { title: '通道管理', icon: 'Connection' },
      },
      {
        path: 'edge-device',
        name: 'EdgeDeviceList',
        component: loadEdgeDeviceList,
        meta: { title: '边缘设备', icon: 'Cpu' },
      },
      {
        path: 'edge-device/:id',
        name: 'EdgeDeviceDetail',
        component: () => import('@/views/edge-device/EdgeDeviceDetailRouter.vue'),
        meta: { title: '边缘设备详情', hidden: true },
      },
      {
        // 数据来源（数据流架构 v1 §五 M4）：单页两个 Tab。
        //   Tab1「来源总览」只读（自动派生）
        //   Tab2「来源组」可写（用户手动创建，唯一的主备/复合入口）
        // Tab 由 ?tab= 驱动，链接可分享、可直达来源组。
        path: 'data-sources',
        name: 'DataSourcePage',
        component: () => import('@/views/data-source/DataSourcePage.vue'),
        meta: { title: '数据来源', icon: 'Link' },
      },
      {
        // 旧路径保留为**重定向**：既有书签、文档链接、外部脚本仍可用。
        // 不直接删除路由，否则用户点旧链接会看到 404（体验断崖）。
        //
        // ⚠ 这里刻意**不在 redirect 里写 path 字面量**（用 name 而非 path 跳转）：
        // 本仓的路由扫描门禁按「每个对象块里首个 path: 字符串」建索引，
        // redirect 目标若写成 path 字面量，会被当成一个独立路由块并与之撞键，
        // 让门禁误判业务页变成了顶层非业务路由。用 name 表达同一语义且不干扰扫描。
        path: 'source-groups',
        redirect: { name: 'DataSourcePage', query: { tab: 'groups' } },
      },
      {
        path: 'data',
        name: 'DataPanel',
        component: () => import('@/views/data/DataPanel.vue'),
        meta: { title: '数据面板', icon: 'DataLine' },
      },
      {
        path: 'firmware',
        name: 'FirmwareManage',
        component: () => import('@/views/firmware/FirmwareManage.vue'),
        meta: { title: '固件管理', icon: 'Files' },
      },
      {
        path: 'device-configs',
        name: 'DeviceConfigList',
        component: () => import('@/views/config/DeviceConfigList.vue'),
        meta: { title: '配置模板', icon: 'Setting' },
      },
      {
        path: 'monitor',
        name: 'Monitor',
        component: () => import('@/views/monitor/Monitor.vue'),
        meta: { title: '系统监控', icon: 'DataAnalysis' },
      },
      {
        path: 'alerts',
        name: 'AlertRules',
        component: () => import('@/views/alert/AlertRules.vue'),
        meta: { title: '告警规则', icon: 'Bell' },
      },
      {
        path: 'automation',
        name: 'AutomationRules',
        component: () => import('@/views/automation/AutomationRules.vue'),
        meta: { title: '自动化策略', icon: 'SetUp' },
      },
      {
        // 外发通知通道：列表 + 分页 + 删除。
        path: 'notification-channels',
        name: 'NotificationChannels',
        component: () => import('@/views/notification/NotificationChannels.vue'),
        meta: { title: '通知通道', icon: 'Bell' },
      },
      {
        // 投递审计（P2-A）：只读列表 + channel_id/state 过滤 + 真分页，与通知通道同域相邻。
        path: 'notification-deliveries',
        name: 'NotificationDeliveries',
        component: () => import('@/views/notification/NotificationDeliveries.vue'),
        meta: { title: '投递审计', icon: 'Tickets' },
      },
      {
        path: 'profile',
        name: 'Profile',
        component: () => import('@/views/profile/Profile.vue'),
        meta: { title: '个人设置', icon: 'Setting', hiddenInMenu: true },
      },
    ],
  },
  // 403 无权限
  {
    path: '/403',
    name: 'Forbidden',
    component: () => import('@/views/error/Forbidden.vue'),
    meta: { requiresAuth: false },
  },
  // 离线 UI 验证：注入模拟数据渲染 BMS 指标区，无需后端/登录（仅开发环境）。
  // DEV 门禁：生产构建时 import.meta.env.DEV 为 false，路由与懒加载 chunk 均被
  // Vite 静态消除——MockBmsPanel 对 edgeDeviceApi 的 mock 补丁不可能进入生产。
  ...(import.meta.env.DEV ? [{
    path: '/dev/mock-bms',
    name: 'MockBmsPanel',
    component: () => import('@/dev/MockBmsPanel.vue'),
    meta: { requiresAuth: false, hidden: true },
  }, {
    // BMS 详情页设计稿像素级预览（designs/bms.png 复刻，静态 mock 数据，带 DEV 水印）。
    path: '/dev/bms-demo',
    name: 'BmsDemoPage',
    component: () => import('@/dev/BmsDemoPage.vue'),
    meta: { requiresAuth: false, hidden: true },
  }, {
    // BMS 设备详情页「移动端改版」视觉稿：A/B/C 三方案可切换，供评审对比。
    // 纯静态 mock（不接 API），只读不改任何既有页面 —— 评审通过后才进入实现。
    path: '/dev/mobile-redesign',
    name: 'MobileRedesignDemo',
    component: () => import('@/dev/MobileRedesignDemo.vue'),
    meta: { requiresAuth: false, hidden: true },
  }, {
    // 逆变器功率流向四工况（放电 / 充电 / 静止 / 读数矛盾）：方向判定的离线验证页。
    // 需要登录真设备页才能看到的组件，这里用固定 mock 覆盖全部分支（含箭头方向）。
    path: '/dev/mock-power-flow',
    name: 'MockPowerFlowPanel',
    component: () => import('@/dev/MockPowerFlowPanel.vue'),
    meta: { requiresAuth: false, hidden: true },
  }] : []),
  // 404 兜底（必须放最后）
  {
    path: '/:pathMatch(.*)*',
    name: 'NotFound',
    component: () => import('@/views/error/NotFound.vue'),
    meta: { requiresAuth: false },
  },
]

const router = createRouter({
  // 子路径前缀部署（反代 /ehome-dev 场景）：history base 跟随 VITE_BASE_PATH
  history: createWebHistory(import.meta.env.VITE_BASE_PATH || '/'),
  routes,
})

// 路由守卫
router.beforeEach(async (to, _from) => {
  const userStore = useUserStore()
  const wsStore = useWebSocketStore()
  // 进度反馈：懒加载 chunk 下载/路由解析耗时无法预测，开始导航即唤起顶部进度条
  useRouteProgress().start()

  // 1. 认证检查（HttpOnly Cookie 会话；令牌对 JS 不可见，不再检查 token 字符串）。
  //    · 登录态由「非敏感用户缓存 + 服务端 /account 探测/401」驱动：
  //      冷启动/刷新后首次导航若带缓存用户，先向 /account 确认一次会话（仅一次）；
  //      网络错误保留缓存用户（fail-open），后续 API 401 由 axios 拦截器统一收敛。
  //    · 会话被权威判定失效（HTTP 401 / WS 探测 401）后必须放行 /login，
  //      否则会形成「踢回 /login → 守卫又弹回 /dashboard」的活锁。
  if (userStore.needsSessionProbe) {
    await userStore.ensureSession()
  }
  const sessionInvalid = wsStore.isCurrentSessionInvalidated()
  const authenticated = userStore.isLoggedIn && !sessionInvalid
  if (to.meta.requiresAuth && !authenticated) {
    const query: Record<string, string> = { redirect: to.fullPath }
    if (sessionInvalid) query.reason = 'session_expired'
    return { path: '/login', query }
  }
  // 仅「确实未失效」时才把 /login 弹回首页；失效态必须放过，否则用户到不了登录页
  if (to.path === '/login' && authenticated) {
    return '/dashboard'
  }
})

// 导航完成/失败时收敛进度条（收满后淡出）。
// 注意 afterEach 在重定向链最后一段成功后触发（而非每次重定向），
// 与 beforeEach 的 start() 防重入配合，避免进度条过早消失。
router.afterEach(() => {
  useRouteProgress().done()
})

// 导航错误（如懒加载 chunk 加载失败）：收敛进度条 + 推进更新状态机（§6.4 通道 4）。
//
// 判据分两层，且都**不改变既有视觉收敛**（进度条照旧 fail）：
//  ① 命中模块加载特征串 ⇒ blocked（旧 hash 已不存在，页面已无法正常导航）；
//  ② 处于 stale 期间发生导航失败 ⇒ 同样 blocked（§6.4 状态机 blocked 行的后半句）——
//     此时页面引用的资源本就可能已被替换，刷新是唯一出路；仍要用户点击，不自动刷新。
// 其余导航错误（守卫抛错、组件 setup 抛错等）只收敛进度条，不弹「必须刷新」——
// 那是误导，用户刷新后同样会失败。
router.onError((error) => {
  useRouteProgress().fail()
  const detail = error instanceof Error ? `${error.name}: ${error.message}` : String(error)
  if (isModuleLoadFailure(error)) {
    useAppUpdateStore().handleModuleLoadFailure(detail)
    return
  }
  // store 可能拿不到（pinia 未安装的极端场景 / 直接 import router 的单测）：静默跳过
  try {
    const appUpdate = useAppUpdateStore()
    if (appUpdate.state === 'stale') appUpdate.markBlocked('navigation failed: ' + detail)
  } catch {
    /* noop */
  }
})

export default router
