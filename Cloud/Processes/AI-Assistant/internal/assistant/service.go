package assistant

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"smart-home/ai-assistant/internal/config"
	"smart-home/ai-assistant/internal/ledger"
	"smart-home/ai-assistant/internal/protocol"
)

type Agent interface {
	Ready() bool
	Complete(context.Context, protocol.Request) (string, error)
}
type Service struct {
	cfg    config.Config
	agent  Agent
	output io.Writer
	logger *slog.Logger
	store  *ledger.Store
	queue  chan job
}

type result struct {
	Answer string `json:"answer,omitempty"`
	Error  string `json:"error,omitempty"`
}
type job struct {
	request protocol.Request
	reply   chan result
}

func New(c config.Config, agent Agent, output io.Writer, logger *slog.Logger) (*Service, error) {
	store, err := ledger.New(c.Join(".runtime", "requests"), c.CacheEntries, c.CacheTTL)
	if err != nil {
		return nil, err
	}
	return &Service{c, agent, output, logger, store, make(chan job, c.QueueSize)}, nil
}
func (s *Service) Submit(ctx context.Context, request protocol.Request) error {
	return s.submit(ctx, request, nil)
}
func (s *Service) submit(ctx context.Context, request protocol.Request, reply chan result) error {
	if err := request.Validate(s.cfg.MaxTextRunes); err != nil {
		return err
	}
	if !protocol.HasWakeWord(request.Text) {
		if reply != nil {
			return fmt.Errorf("missing wake word")
		}
		return nil
	}
	request.RequestID = strings.ToLower(request.RequestID)
	select {
	case s.queue <- job{request: request, reply: reply}:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}
func (s *Service) Worker(ctx context.Context) {
	var last time.Time
	interval := time.Minute / time.Duration(s.cfg.RatePerMinute)
	for {
		select {
		case <-ctx.Done():
			return
		case item := <-s.queue:
			request := item.request
			respond := func(r result) {
				if item.reply != nil {
					item.reply <- r
				}
			}
			if wait := time.Until(last.Add(interval)); wait > 0 {
				timer := time.NewTimer(wait)
				select {
				case <-ctx.Done():
					timer.Stop()
					return
				case <-timer.C:
				}
			}
			if time.Since(request.Timestamp) > s.cfg.AgentTimeout {
				s.logger.Warn("ASSISTANT request expired in queue", "request_id", request.RequestID)
				respond(result{Error: "request expired"})
				continue
			}
			if !s.agent.Ready() {
				s.logger.Warn("ASSISTANT agent is not configured or unavailable", "request_id", request.RequestID)
				respond(result{Error: "assistant unavailable"})
				continue
			}
			fresh, err := s.store.Begin(request)
			if err != nil {
				s.logger.Error("ASSISTANT request rejected", "request_id", request.RequestID, "error", err)
				respond(result{Error: "request rejected"})
				continue
			}
			if !fresh {
				s.logger.Info("ASSISTANT duplicate request ignored", "request_id", request.RequestID)
				respond(result{Error: "duplicate request"})
				continue
			}
			last = time.Now()
			answer, err := s.process(ctx, request)
			if err != nil {
				respond(result{Error: "assistant request failed"})
			} else {
				respond(result{Answer: answer})
			}
		}
	}
}
func (s *Service) process(parent context.Context, request protocol.Request) (string, error) {
	started := time.Now()
	ctx, cancel := context.WithTimeout(parent, s.cfg.AgentTimeout)
	defer cancel()
	turn := s.cfg.Join(".runtime", "turns", request.RequestID)
	if err := os.MkdirAll(turn, 0700); err != nil {
		s.failed(request.RequestID, "turn_prepare_failed")
		return "", fmt.Errorf("turn preparation failed")
	}
	defer os.RemoveAll(turn)
	expiry := strconv.FormatInt(time.Now().Add(s.cfg.AgentTimeout).Unix(), 10)
	if err := os.WriteFile(filepath.Join(turn, "permit"), []byte(expiry+"\n"), 0600); err != nil {
		s.failed(request.RequestID, "turn_prepare_failed")
		return "", fmt.Errorf("turn preparation failed")
	}
	answer, err := s.agent.Complete(ctx, request.Normalize(time.Now().UTC(), s.cfg.SensorMaxAge))
	// Revoke permission before another request can start; timed-out late tool
	// calls cannot borrow a new turn's identity or publish an additional action.
	_ = os.Remove(filepath.Join(turn, "permit"))
	if err != nil {
		s.failed(request.RequestID, "agent_failed")
		s.logger.Warn("ASSISTANT agent request failed", "request_id", request.RequestID, "error", err, "duration", time.Since(started))
		return "", err
	}
	if strings.TrimSpace(answer) == "" {
		s.failed(request.RequestID, "empty_answer")
		return "", fmt.Errorf("empty answer")
	}
	if err := s.store.Finish(request.RequestID, "completed"); err != nil {
		s.logger.Error("ASSISTANT completion could not be recorded", "request_id", request.RequestID)
		return "", err
	}
	if _, err := fmt.Fprintln(s.output, strings.TrimSpace(answer)); err != nil {
		s.logger.Error("ASSISTANT stdout failed", "request_id", request.RequestID)
	}
	s.logger.Info("ASSISTANT request completed", "request_id", request.RequestID, "duration", time.Since(started))
	return strings.TrimSpace(answer), nil
}
func (s *Service) failed(id, code string) {
	if err := s.store.Finish(id, code); err != nil {
		s.logger.Error("ASSISTANT failure could not be recorded", "request_id", id)
	}
}

// Serve accepts newline-delimited JSON; requests can opt in to a reply.
// Closing Control's connection does not cancel an accepted assistant request.
func (s *Service) Serve(ctx context.Context) error {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	if err := os.MkdirAll(filepath.Dir(s.cfg.SocketPath), 0700); err != nil {
		return err
	}
	if info, err := os.Lstat(s.cfg.SocketPath); err == nil {
		if info.Mode()&os.ModeSocket == 0 {
			return fmt.Errorf("refusing to replace non-socket ASSISTANT path")
		}
		connection, err := net.DialTimeout("unix", s.cfg.SocketPath, time.Second)
		if err == nil {
			connection.Close()
			return fmt.Errorf("another ASSISTANT process is listening")
		}
		if !errors.Is(err, syscall.ECONNREFUSED) {
			return fmt.Errorf("cannot inspect existing ASSISTANT socket: %w", err)
		}
		if err := os.Remove(s.cfg.SocketPath); err != nil {
			return err
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	listener, err := net.ListenUnix("unix", &net.UnixAddr{Name: s.cfg.SocketPath, Net: "unix"})
	if err != nil {
		return err
	}
	defer listener.Close()
	if err := os.Chmod(s.cfg.SocketPath, 0600); err != nil {
		return err
	}
	go func() { <-ctx.Done(); _ = listener.Close() }()
	var workers sync.WaitGroup
	defer func() { cancel(); workers.Wait() }()
	slots := make(chan struct{}, s.cfg.MaxConnections)
	s.logger.Info("ASSISTANT listening on UNIX socket", "path", s.cfg.SocketPath)
	for {
		connection, err := listener.AcceptUnix()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		select {
		case slots <- struct{}{}:
			workers.Add(1)
			go func() {
				defer workers.Done()
				defer func() { <-slots }()
				defer connection.Close()
				stop := context.AfterFunc(ctx, func() { _ = connection.Close() })
				defer stop()
				_ = connection.SetReadDeadline(time.Now().Add(s.cfg.AgentTimeout))
				scanner := bufio.NewScanner(connection)
				scanner.Buffer(make([]byte, 4096), s.cfg.MaxFrameBytes)
				for scanner.Scan() {
					request, err := protocol.Decode(scanner.Bytes(), s.cfg.MaxTextRunes)
					if err != nil {
						s.logger.Warn("Invalid ASSISTANT frame", "error", err)
						continue
					}
					var reply chan result
					if request.ExpectReply {
						reply = make(chan result, 1)
					}
					if err := s.submit(ctx, request, reply); err != nil {
						if reply != nil {
							_ = json.NewEncoder(connection).Encode(result{Error: "request rejected"})
						}
						if ctx.Err() == nil {
							s.logger.Warn("ASSISTANT frame rejected", "error", err)
						}
						continue
					}
					if reply != nil {
						select {
						case response := <-reply:
							_ = connection.SetWriteDeadline(time.Now().Add(5 * time.Second))
							_ = json.NewEncoder(connection).Encode(response)
						case <-ctx.Done():
							return
						}
					}
				}
				if err := scanner.Err(); err != nil && ctx.Err() == nil {
					s.logger.Warn("ASSISTANT socket read failed", "error", err)
				}
			}()
		default:
			connection.Close()
			s.logger.Warn("ASSISTANT connection limit reached")
		}
	}
}
