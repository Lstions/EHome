import type { RouteLocationRaw } from 'vue-router'
import { deepLinks } from '@/utils/deepLinks'

export interface ActionEntry {
  title: string
  subtitle?: string
  aliases: readonly string[]
  to: RouteLocationRaw
}

/**
 * 高频动作目录：只收「带参数跳转」或「非菜单项」的动作，避免与普通页面入口重复。
 * 字段目录/数据源总览不在这里另建动作，由页面组「数据源管理」的别名覆盖。
 */
export const ACTION_CATALOG: readonly ActionEntry[] = [
  {
    title: '来源组管理',
    subtitle: '数据源管理 · 来源组',
    aliases: ['来源组', '设备分组', 'source group', '分组管理'],
    to: deepLinks.dataSourceTab('groups'),
  },
  {
    title: '新建节点',
    subtitle: '打开节点列表并弹出新增窗口',
    aliases: ['添加节点', '注册节点', 'add node'],
    to: deepLinks.nodeList({ action: 'add' }),
  },
  {
    title: '离线节点',
    subtitle: '筛选当前离线的节点',
    aliases: ['掉线节点', '离线筛选', 'offline'],
    to: deepLinks.nodeList({ status: 'offline' }),
  },
  {
    title: '个人设置',
    subtitle: '账号资料与密码设置',
    aliases: ['个人中心', '账号设置', '修改密码', '设置', 'profile'],
    to: deepLinks.page('/profile'),
  },
]
