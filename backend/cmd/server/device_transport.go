package main

import (
	"context"
	"errors"
	"fmt"
	"time"

	"ehome/backend/internal/config"
	"ehome/backend/internal/deviceauth"
	"ehome/backend/internal/deviceauth/psktls"
	"ehome/backend/internal/nodemgr"
	"ehome/backend/internal/transport"
	"ehome/backend/pkg/logger"
	"ehome/backend/pkg/protoframe"
)

// device_transport.go -- brings up the 3.0 device-facing listener.
//
// # Why this is a separate file, and why it is opt-in
//
// Design §7.3 stages MQTT retirement as P0..P4, and P0 is "the backend listens
// on BOTH MQTT and TCP". This file is that step. It is off unless
// device.enabled is true in config, so deploying this build changes NOTHING
// until an operator opts in -- which is what makes the rollout reversible.
//
// # The two failures worth designing against
//
//  1. A half-configured listener that silently does not start. Then "I enabled
//     it" and "the device cannot connect" look identical from the outside.
//     => config validation refuses partial settings, and this function returns
//     a hard error rather than logging and continuing.
//
//  2. A listener that comes up but is unreachable from the routing layer.
//     Then devices connect, send Hello, and get no HelloAck -- which looks
//     like a firmware bug. => the Registry created here is the SAME object
//     handed to the downlink bridge below; there is no second instance.

// deviceTransport bundles what the rest of main() needs.
type deviceTransport struct {
	server   *transport.Server
	stopFunc context.CancelFunc
	// keyMgr 仅在 auth_mode=psk 时非 nil；ownKeyMgr 表示由本函数创建（需在 stop 时关闭）。
	// main.go 的 KeyManager 由自己持有并传给 startDeviceTransport，避免重复加载/双份状态。
	keyMgr    *psktls.KeyManager
	ownKeyMgr bool
}

// openDeviceKeyManager 为 auth_mode=psk 构造启动期 KeyManager（允许空/仅注释 key 文件，
// 缺失/不可读/非法 fail-closed）；其他模式或设备监听未启用时返回 (nil, nil)。
// main.go 必须在 ClaimManager 与设备监听启动前调用，并把同一实例传给 startDeviceTransport。
func openDeviceKeyManager(cfg *config.Config) (*psktls.KeyManager, error) {
	if cfg == nil || !cfg.Device.Enabled {
		return nil, nil
	}
	mode, err := deviceauth.ResolveMode(cfg.Device.AuthMode)
	if err != nil {
		return nil, fmt.Errorf("device transport: %w", err)
	}
	if mode != deviceauth.ModePSK {
		return nil, nil
	}
	km, err := psktls.OpenKeyManager(cfg.Device.PSKFile)
	if err != nil {
		return nil, fmt.Errorf("device transport: load PSK key file: %w", err)
	}
	return km, nil
}

// startDeviceTransport loads the configured authentication material, starts
// the listener and returns a bridge that prefers it. Returns (nil, nil) when
// the feature is disabled.
func startDeviceTransport(cfg *config.Config, onFrame transport.FrameCallback, reg *transport.Registry, keyManagers ...*psktls.KeyManager) (*deviceTransport, error) {
	if !cfg.Device.Enabled {
		return nil, nil
	}

	mode, err := deviceauth.ResolveMode(cfg.Device.AuthMode)
	if err != nil {
		return nil, fmt.Errorf("device transport: %w", err)
	}
	if err := (deviceauth.Config{
		Mode:          mode,
		CertFile:      cfg.Device.CertFile,
		KeyFile:       cfg.Device.KeyFile,
		ClientCAFiles: cfg.Device.EffectiveClientCAFiles(),
		PSKFile:       cfg.Device.PSKFile,
	}).Validate(); err != nil {
		return nil, fmt.Errorf("device transport: %w", err)
	}

	var auth deviceauth.Authenticator
	var identify func(protoframe.Header, []byte) (string, error)
	caFiles := cfg.Device.EffectiveClientCAFiles()
	var keyMgr *psktls.KeyManager
	ownKeyMgr := false

	switch mode {
	case deviceauth.ModePSK:
		if len(caFiles) > 0 || cfg.Device.CertFile != "" || cfg.Device.KeyFile != "" {
			logger.Warnf("Device transport: auth_mode=psk ignores configured certificate material " +
				"(cert_file/key_file/client_ca_file/client_ca_files); PSK authenticates devices without TLS certificates")
		}
		// 复用 main.go 构造好的 KeyManager（热切换实例）；未传入时自行打开（保持
		// startDeviceTransport 对单测的既有调用签名兼容）。
		if len(keyManagers) > 0 && keyManagers[0] != nil {
			keyMgr = keyManagers[0]
		} else {
			keyMgr, err = psktls.OpenKeyManager(cfg.Device.PSKFile)
			if err != nil {
				return nil, fmt.Errorf("device transport: load PSK key file: %w", err)
			}
			ownKeyMgr = true
		}
		if keyMgr.Authenticator() == nil {
			if ownKeyMgr {
				keyMgr.Close()
			}
			return nil, errors.New("device transport: PSK authenticator is unavailable")
		}
		auth = keyMgr.Authenticator()
		logger.Infof("Device transport auth: auth_mode=psk psk_entries=%d", keyMgr.Authenticator().KeyCount())

	case deviceauth.ModeTLS, deviceauth.ModeMTLS:
		if mode == deviceauth.ModeTLS && len(caFiles) > 0 {
			logger.Warnf("Device transport: auth_mode=tls ignores configured client CA files " +
				"(client certificates are not requested or verified in tls mode)")
		}
		a, err := deviceauth.NewTLSAuthenticator(deviceauth.TLSAuthConfig{
			Mode:          mode,
			CertFile:      cfg.Device.CertFile,
			KeyFile:       cfg.Device.KeyFile,
			ClientCAFiles: caFiles,
		})
		if err != nil {
			return nil, fmt.Errorf("device transport: %w", err)
		}
		auth = a
		if mode == deviceauth.ModeTLS {
			identify = nodemgr.IdentifyFirstFrame
		}
		logger.Infof("Device transport auth: auth_mode=%s", mode)

	default:
		return nil, fmt.Errorf("device transport: unsupported auth_mode %q", mode)
	}

	srv, err := transport.New(transport.Config{
		Addr:             cfg.Device.Addr,
		Registry:         reg,
		Authenticator:    auth,
		Identify:         identify,
		ReadTimeout:      secondsOrDefault(cfg.Device.ReadTimeoutSec, 0),
		WriteTimeout:     secondsOrDefault(cfg.Device.WriteTimeoutSec, 10*time.Second),
		HandshakeTimeout: 10 * time.Second,
		Logger:           logger.Current(),
		OnFrame:          onFrame,
	})
	if err != nil {
		if ownKeyMgr && keyMgr != nil {
			keyMgr.Close()
		}
		return nil, fmt.Errorf("device transport: %w", err)
	}
	if err := srv.Listen(); err != nil {
		if ownKeyMgr && keyMgr != nil {
			keyMgr.Close()
		}
		return nil, err
	}

	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		if err := srv.Serve(ctx); err != nil {
			logger.Errorf("Device transport stopped: %v", err)
		}
	}()

	logger.Infof("Device transport listening addr=%s auth_mode=%s", srv.Addr(), mode)
	if mode == deviceauth.ModeTLS {
		logger.Warnf("Device transport auth_mode=tls is UNAUTHENTICATED: any client that completes TLS " +
			"may self-report any node_id in its first frame. Use only on an isolated/trusted network; " +
			"prefer auth_mode=psk.")
	}

	return &deviceTransport{
		server:    srv,
		stopFunc:  cancel,
		keyMgr:    keyMgr,
		ownKeyMgr: ownKeyMgr,
	}, nil
}

// stop shuts the listener down and cancels Serve.
func (d *deviceTransport) stop() {
	if d == nil {
		return
	}
	if d.stopFunc != nil {
		d.stopFunc()
	}
	if d.server != nil {
		if err := d.server.Close(); err != nil {
			logger.Warnf("Device transport close: %v", err)
		} else {
			logger.Infof("Device transport stopped")
		}
	}
	if d.ownKeyMgr && d.keyMgr != nil {
		d.keyMgr.Close()
	}
}

func secondsOrDefault(sec int, def time.Duration) time.Duration {
	if sec <= 0 {
		return def
	}
	return time.Duration(sec) * time.Second
}
