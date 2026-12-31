import type { RouteLocationRaw } from 'vue-router'

export type SearchGroupKey = 'page' | 'action' | 'node' | 'device'

export type SearchItemKind = 'page' | 'action' | 'resource'

export interface SearchItem {
  id: string
  group: SearchGroupKey
  kind: SearchItemKind
  title: string
  subtitle?: string
  badge?: string
  to: RouteLocationRaw
  secondaryTo?: RouteLocationRaw
  secondaryLabel?: string
}

export interface SearchContext {
  query: string
  limit: number
}

export interface SearchProvider {
  readonly group: SearchGroupKey
  search(ctx: SearchContext): Promise<SearchItem[]>
}
