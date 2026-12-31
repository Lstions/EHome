import { describe, it, expect, beforeEach, afterEach, vi } from 'vitest'

// hoisted: factory 内部可以使用
const { mockRequestUse, mockResponseFulfilled, mockResponseRejected, createConfig, mockClearSessionCaches } = vi.hoisted(() => ({
  mockRequestUse: vi.fn(),
  mockResponseFulfilled: vi.fn(),
  mockResponseRejected: vi.fn(),
  createConfig: { current: null as any },
  mockClearSessionCaches: vi.fn(),
}))

vi.mock('@/utils/sessionCache', () => ({ clearSessionCaches: mockClearSessionCaches }))

vi.mock('axios', () => {
  const instance = {
    interceptors: {
      request: { use: (...args: any[]) => mockRequestUse(...args) },
      response: { use: (ok: any, err: any) => {
        mockResponseFulfilled.mockImplementation(ok)
        mockResponseRejected.mockImplementation(err)
      } },
    },
  }
  return {
    default: { create: (config: any) => { createConfig.current = config; return instance }, ...instance },
    create: (config: any) => { createConfig.current = config; return instance },
  }
})

// import 在 mock 之后
import apiClient, { ApiError, isApiErrorCode } from '../client'
import { isAuthSessionInvalidated, resetAuthSessionState } from '@/utils/authSession'
void apiClient // 触发模块加载 + 拦截器注册

describe('apiClient 拦截器', () => {
  beforeEach(() => {
    localStorage.clear()
    sessionStorage.clear()
    resetAuthSessionState()
  })

  afterEach(() => {
    vi.clearAllMocks()
    vi.unstubAllEnvs()
  })

  it('实例配置：withCredentials=true + 默认头 X-Requested-With: XMLHttpRequest + 无 Authorization 注入', () => {
    expect(createConfig.current).toMatchObject({
      withCredentials: true,
      headers: { 'X-Requested-With': 'XMLHttpRequest' },
    })
    expect(createConfig.current.headers.Authorization).toBeUndefined()
    // 请求拦截器已移除：不再从 localStorage/sessionStorage 读取 token 拼 Bearer
    expect(mockRequestUse).not.toHaveBeenCalled()
  })

  it('不再有 token 存储读取（即使 localStorage 残留旧 token 也不注入 Authorization）', () => {
    localStorage.setItem('token', 'legacy-token')
    expect(createConfig.current.headers.Authorization).toBeUndefined()
    expect(mockRequestUse).not.toHaveBeenCalled()
  })

  it('业务 code 非 200 时 reject with message', async () => {
    const handler = mockResponseFulfilled.getMockImplementation() as any
    await expect(handler({ data: { code: 400, message: '参数错误' } })).rejects.toThrow('参数错误')
  })

  it('保留 HTTP 响应和机器错误码供错误分派', async () => {
    const handler = mockResponseRejected.getMockImplementation() as any
    const response = { status: 409, data: { message: 'confirmation expired', error_code: 'confirmation_expired' } }
    let caught: unknown
    try {
      await handler({ response, message: 'Request failed' })
    } catch (error) {
      caught = error
    }
    expect(caught).toBeInstanceOf(ApiError)
    expect((caught as ApiError).response).toBe(response)
    expect((caught as ApiError).status).toBe(409)
    expect(isApiErrorCode(caught, 'confirmation_expired')).toBe(true)
  })

  it('保留传输层错误码：超时/断网的可读文案依赖它', async () => {
    const handler = mockResponseRejected.getMockImplementation() as any
    let caught: unknown
    try {
      await handler({ config: { url: '/api/v1/edge-devices' }, message: 'timeout of 10000ms exceeded', code: 'ECONNABORTED' })
    } catch (error) {
      caught = error
    }
    expect(caught).toBeInstanceOf(ApiError)
    expect((caught as ApiError).code).toBe('ECONNABORTED')
    expect((caught as ApiError).status).toBeUndefined()
  })

  it('业务 code 200 时 resolve data', () => {
    const handler = mockResponseFulfilled.getMockImplementation() as any
    const data = { code: 200, message: 'ok', data: { foo: 1 } }
    expect(handler({ data })).toEqual(data)
  })

  it('业务 code 缺失时 resolve data (向后兼容)', () => {
    const handler = mockResponseFulfilled.getMockImplementation() as any
    const data = { foo: 'bar' }
    expect(handler({ data })).toEqual(data)
  })

  it('已认证请求收到 HTTP 401 时清会话（缓存用户/旧 token/会话缓存）并硬跳 /login?reason=session_expired', async () => {
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin', email: 'a@b' }))
    localStorage.setItem('token', 'legacy-expired-token')
    sessionStorage.setItem('token', 'legacy-expired-session-token')

    // happy-dom location.assign is read-only; replace location for this unit.
    const originalLocation = window.location
    delete (window as any).location
    const assign = vi.fn()
    ;(window as any).location = { ...originalLocation, pathname: '/dashboard', assign }

    const handler = mockResponseRejected.getMockImplementation() as any
    const response = { status: 401, data: { message: 'session expired', error_code: 'SESSION_NOT_FOUND' } }
    await expect(handler({ config: { url: '/api/v1/account' }, response })).rejects.toBeInstanceOf(ApiError)

    expect(localStorage.getItem('user')).toBeNull()
    expect(localStorage.getItem('token')).toBeNull()
    expect(sessionStorage.getItem('token')).toBeNull()
    expect(mockClearSessionCaches).toHaveBeenCalledOnce()
    expect(isAuthSessionInvalidated()).toBe(true)
    // 硬跳转必须带原因参数：登录页据 reason=session_expired 渲染明确的过期说明
    expect(assign).toHaveBeenCalledWith('/login?reason=session_expired')

    // 还原
    ;(window as any).location = originalLocation
  })

  it('已认证请求收到 HTTP 401 时跳转带 VITE_BASE_PATH 前缀的登录页', async () => {
    vi.stubEnv('VITE_BASE_PATH', '/ehome-dev/')
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin' }))

    const originalLocation = window.location
    delete (window as any).location
    const assign = vi.fn()
    ;(window as any).location = { ...originalLocation, pathname: '/dashboard', assign }

    const handler = mockResponseRejected.getMockImplementation() as any
    await expect(handler({ config: { url: '/api/v1/account' }, response: { status: 401 } })).rejects.toBeDefined()

    // 子路径部署时前缀必须保留，且原因参数同样要带上
    expect(assign).toHaveBeenCalledWith('/ehome-dev/login?reason=session_expired')

    // 还原
    ;(window as any).location = originalLocation
  })

  it.each(['/api/v1/auth/login', '/api/v1/auth/login/2fa'])('登录相关端点 %s 的 HTTP 401 不清会话、不跳转（内联错误）', async (url) => {
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin' }))
    const originalLocation = window.location
    delete (window as any).location
    const assign = vi.fn()
    ;(window as any).location = { ...originalLocation, pathname: '/login', assign }

    const handler = mockResponseRejected.getMockImplementation() as any
    const response = { status: 401, data: { message: '用户名或密码错误', error_code: 'INVALID_CREDENTIALS' } }
    await expect(handler({ config: { url }, response, message: 'Request failed' })).rejects.toMatchObject({
      message: '用户名或密码错误',
      response,
    })
    expect(assign).not.toHaveBeenCalled()
    expect(mockClearSessionCaches).not.toHaveBeenCalled()
    expect(isAuthSessionInvalidated()).toBe(false)
    expect(localStorage.getItem('user')).not.toBeNull()
    ;(window as any).location = originalLocation
  })

  it('已在 /login 时收到非登录端点 401：清会话但不重复硬跳（避免刷新循环）', async () => {
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin' }))
    const originalLocation = window.location
    delete (window as any).location
    const assign = vi.fn()
    ;(window as any).location = { ...originalLocation, pathname: '/login', assign }

    const handler = mockResponseRejected.getMockImplementation() as any
    await expect(handler({ config: { url: '/api/v1/account' }, response: { status: 401 } })).rejects.toBeDefined()
    expect(assign).not.toHaveBeenCalled()
    expect(mockClearSessionCaches).toHaveBeenCalledOnce()
    expect(isAuthSessionInvalidated()).toBe(true)
    ;(window as any).location = originalLocation
  })

  it('非 401 HTTP 错误不清会话、不跳 /login', async () => {
    localStorage.setItem('user', JSON.stringify({ id: 1, username: 'admin' }))
    localStorage.setItem('token', 'legacy-still-valid')
    const originalLocation = window.location
    delete (window as any).location
    const assign = vi.fn()
    ;(window as any).location = { ...originalLocation, pathname: '/dashboard', assign }

    const handler = mockResponseRejected.getMockImplementation() as any
    await expect(handler({ config: { url: '/api/v1/account' }, response: { status: 500, data: { message: 'Server Error' } } })).rejects.toThrow('Server Error')
    expect(localStorage.getItem('user')).not.toBeNull()
    expect(isAuthSessionInvalidated()).toBe(false)
    expect(assign).not.toHaveBeenCalled()
    expect(mockClearSessionCaches).not.toHaveBeenCalled()
    ;(window as any).location = originalLocation
  })
})
