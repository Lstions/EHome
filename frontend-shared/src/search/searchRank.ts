/** 空 query 时给所有候选相同的默认分，保留调用方给定的推荐顺序。 */
const DEFAULT_SCORE = 1

function singleScore(q: string, rawTarget: string): number {
  const target = rawTarget.trim().toLowerCase()
  if (!target) return 0
  if (target === q) return 100
  if (target.startsWith(q)) return 80
  if (target.includes(q)) return 60
  return 0
}

/**
 * 计算 query 对标题/别名的匹配分：全等 100 > 前缀 80 > 子串 60，取所有别名与主标题的最高分。
 * 中文没有大小写，统一 toLowerCase 对英文缩写（如 BMS、OTA）同样适用。
 */
export function matchScore(query: string, target: string, aliases?: readonly string[]): number {
  const q = query.trim().toLowerCase()
  if (!q) return DEFAULT_SCORE
  let best = singleScore(q, target)
  for (const alias of aliases ?? []) {
    const score = singleScore(q, alias)
    if (score > best) best = score
    if (best === 100) break
  }
  return best
}

/**
 * 对后端已 LIKE 命中的列表做前端重排：只稳定降序、绝不过滤。
 * 原因：后端可能按序列号、型号或 type 字段命中，而这些词不一定出现在 name 里；
 * 若按 matchScore > 0 过滤，会把后端正确返回的结果误删成空列表。
 */
export function rankBy<T>(
  query: string,
  items: readonly T[],
  textOf: (item: T) => string,
  extraTexts?: (item: T) => string[],
): T[] {
  return items
    .map((item, index) => {
      const extras = extraTexts ? extraTexts(item) : []
      const score = Math.max(matchScore(query, textOf(item)), ...extras.map(t => matchScore(query, t)))
      return { item, index, score }
    })
    .sort((a, b) => (b.score - a.score) || (a.index - b.index))
    .map(entry => entry.item)
}
