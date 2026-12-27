package databus

import (
	"log/slog"
	"strconv"
	"sync"
	"sync/atomic"
	"time"

	"ehome/backend/pkg/metrics"
)

// DataEvent represents a single data report from an ESP32 collector.
type DataEvent struct {
	// EventID is assigned by DataEventBus.Publish when empty. All consumers of
	// one publish observe the same value; terminal history and channel_data use
	// it to match live frames with history entries.
	EventID           string
	DeviceID          string
	ChannelID         uint64
	Timestamp         uint64
	Sequence          uint64
	RawData           []byte
	ErrorCode         uint64
	RequestID         uint64
	EdgeDeviceID      uint64
	CommandIndex      uint64 // per-edge-device command array index
	CommandTemplateID uint64 // ConfigTemplate.ID carried by firmware field 9
	ReceivedAt        time.Time
}

// eventIDBoot distinguishes event IDs across process restarts: a restarted
// server starts its sequence from 1 again, and browser-side dedupe sets may
// still hold IDs from the previous process.
var (
	eventIDBoot = strconv.FormatInt(time.Now().UnixNano(), 36)
	eventIDSeq  atomic.Uint64
)

func nextDataEventID() string {
	return eventIDBoot + "-" + strconv.FormatUint(eventIDSeq.Add(1), 36)
}

// IsPassive identifies uncorrelated terminal data. Scheduler samples use
// request_id=0 too, but carry edge_device_id and must be parsed/stored.
func (e *DataEvent) IsPassive() bool         { return e.RequestID == 0 && e.EdgeDeviceID == 0 }
func (e *DataEvent) IsCommandResponse() bool { return e.RequestID != 0 }
func (e *DataEvent) IsScheduledSample() bool { return e.RequestID == 0 && e.EdgeDeviceID != 0 }

// ShouldPersist reports 「这条事件是否属于要进数据管道的非被动事件」。
//
// 名字沿用历史（来自已退役的 db_persist 消费者：它把每条这样的原始事件写一行
// device_data）。2026-11-11 device_data 整表退役后，该消费者已删除，本方法
// **不再对应任何"持久化原始数据"的行为**，仅被 ShouldParse 复用其语义：
// 被动（无 request_id 且无 edge_device_id）的终端 RX 数据不解析也不落库。
//
// 保留而不是内联进 ShouldParse：两侧共用同一个"非被动"判据，任何一处改动都必须
// 同时影响两者 —— 拆开写迟早会漂移（历史上「调度采样被当成被动数据丢掉」就是
// 这类漂移）。若要重命名，请连 ShouldParse 一起改名并同步 nodemgr 的调用点。
func (e *DataEvent) ShouldPersist() bool { return !e.IsPassive() }
func (e *DataEvent) ShouldParse() bool {
	return e.ShouldPersist() && e.ErrorCode == 0 && len(e.RawData) > 0
}
func (e *DataEvent) IsError() bool { return e.ErrorCode != 0 }

// DataConsumer handles one data-event category.
type DataConsumer interface {
	Name() string
	ShouldHandle(evt DataEvent) bool
	Handle(evt DataEvent)
}

const (
	dataChanBufferSize  = 256
	consumerMailboxSize = 64
)

type consumerWorker struct {
	consumer DataConsumer
	mailbox  chan DataEvent
	done     chan struct{}
	doneOnce sync.Once
}

// DataEventBus has bounded ingress and a dedicated bounded mailbox per
// consumer. Slow parser/DB consumers can therefore never delay terminal/WS
// delivery or create unbounded goroutines.
type DataEventBus struct {
	mu         sync.RWMutex
	consumers  map[string]*consumerWorker
	dataChan   chan DataEvent
	dispatchWG sync.WaitGroup
	workerWG   sync.WaitGroup
	dropped    atomic.Uint64
	stopped    atomic.Bool
	stopCh     chan struct{}
	stopOnce   sync.Once
}

func NewDataEventBus() *DataEventBus {
	bus := &DataEventBus{
		consumers: make(map[string]*consumerWorker),
		dataChan:  make(chan DataEvent, dataChanBufferSize),
		stopCh:    make(chan struct{}),
	}
	bus.dispatchWG.Add(1)
	go bus.dispatch()
	return bus
}

// Publish is non-blocking and safe after Stop. Under ingress pressure it drops
// an oldest event to retain the latest state.
func (bus *DataEventBus) Publish(evt DataEvent) {
	// Assign here, once, so every consumer receives the same ID. Callers may
	// supply their own ID (tests/replays); an existing value is never overwritten.
	if evt.EventID == "" {
		evt.EventID = nextDataEventID()
	}
	if bus.stopped.Load() {
		return
	}
	select {
	case <-bus.stopCh:
		return
	default:
	}
	select {
	case bus.dataChan <- evt:
		return
	default:
	}
	select {
	case <-bus.dataChan:
		bus.recordDrop()
	default:
	}
	select {
	case bus.dataChan <- evt:
	case <-bus.stopCh:
	default:
		bus.recordDrop()
	}
}

func (bus *DataEventBus) recordDrop() {
	bus.dropped.Add(1)
	metrics.DataEventBusDroppedTotal.Inc()
}

func (bus *DataEventBus) Register(c DataConsumer) {
	if c == nil || bus.stopped.Load() {
		return
	}
	worker := &consumerWorker{
		consumer: c,
		mailbox:  make(chan DataEvent, consumerMailboxSize),
		done:     make(chan struct{}),
	}
	bus.mu.Lock()
	if _, exists := bus.consumers[c.Name()]; exists || bus.stopped.Load() {
		bus.mu.Unlock()
		return
	}
	bus.consumers[c.Name()] = worker
	bus.workerWG.Add(1)
	bus.mu.Unlock()
	go bus.runConsumer(worker)
	slog.Info("databus: consumer registered", "name", c.Name())
}

// Unregister detaches and terminates a consumer worker. The mailbox is not
// closed because fanout may hold a snapshot; done is safe to select on.
func (bus *DataEventBus) Unregister(name string) {
	bus.mu.Lock()
	worker, exists := bus.consumers[name]
	if exists {
		delete(bus.consumers, name)
	}
	bus.mu.Unlock()
	if exists {
		worker.doneOnce.Do(func() { close(worker.done) })
		slog.Info("databus: consumer unregistered", "name", name)
	}
}

func (bus *DataEventBus) DroppedCount() uint64 { return bus.dropped.Load() }

// Stop is idempotent. MQTT producers observe stopped and cannot send to a
// closed channel; workers terminate without close/send races.
func (bus *DataEventBus) Stop() {
	bus.stopOnce.Do(func() {
		bus.stopped.Store(true)
		close(bus.stopCh)
		bus.mu.RLock()
		workers := make([]*consumerWorker, 0, len(bus.consumers))
		for _, worker := range bus.consumers {
			workers = append(workers, worker)
		}
		bus.mu.RUnlock()
		for _, worker := range workers {
			worker.doneOnce.Do(func() { close(worker.done) })
		}
	})
	bus.dispatchWG.Wait()
	bus.workerWG.Wait()
}

func (bus *DataEventBus) dispatch() {
	defer bus.dispatchWG.Done()
	for {
		select {
		case <-bus.stopCh:
			return
		case evt := <-bus.dataChan:
			bus.fanout(evt)
		}
	}
}

func (bus *DataEventBus) fanout(evt DataEvent) {
	bus.mu.RLock()
	workers := make([]*consumerWorker, 0, len(bus.consumers))
	for _, worker := range bus.consumers {
		workers = append(workers, worker)
	}
	bus.mu.RUnlock()
	for _, worker := range workers {
		if !worker.consumer.ShouldHandle(evt) {
			continue
		}
		select {
		case worker.mailbox <- evt:
			continue
		case <-worker.done:
			continue
		default:
		}
		select {
		case <-worker.mailbox:
			bus.recordDrop()
		case <-worker.done:
			continue
		default:
		}
		select {
		case worker.mailbox <- evt:
		case <-worker.done:
			continue
		case <-bus.stopCh:
			return
		default:
			bus.recordDrop()
		}
	}
}

func (bus *DataEventBus) runConsumer(worker *consumerWorker) {
	defer bus.workerWG.Done()
	for {
		select {
		case <-worker.done:
			return
		case evt := <-worker.mailbox:
			func() {
				defer func() {
					if r := recover(); r != nil {
						slog.Error("databus: consumer panic", "consumer", worker.consumer.Name(), "panic", r)
					}
				}()
				worker.consumer.Handle(evt)
			}()
		}
	}
}
