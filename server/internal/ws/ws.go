// Package ws serves the WebSocket endpoint /ws: it performs the hello
// handshake and pumps messages between the connection and the session runtime.
package ws

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"sync"
	"time"

	"github.com/coder/websocket"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
	"github.com/CedricSinger/ReaCollab/server/internal/session"
)

// Handler is the /ws HTTP handler.
type Handler struct {
	Manager      *session.Manager
	Logger       *slog.Logger
	ReadLimit    int64         // max message size (default 32 MiB)
	HelloTimeout time.Duration // (default 10s)
	WriteTimeout time.Duration // (default 15s)
	SendBuffer   int           // queued outgoing messages per client (default 1024)

	once sync.Once
}

func (h *Handler) defaults() {
	h.once.Do(h.setDefaults)
}

func (h *Handler) setDefaults() {
	if h.ReadLimit == 0 {
		h.ReadLimit = 32 << 20
	}
	if h.HelloTimeout == 0 {
		h.HelloTimeout = 10 * time.Second
	}
	if h.WriteTimeout == 0 {
		h.WriteTimeout = 15 * time.Second
	}
	if h.SendBuffer == 0 {
		h.SendBuffer = 1024
	}
	if h.Logger == nil {
		h.Logger = slog.Default()
	}
}

func (h *Handler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	h.defaults()
	// Native clients send no Origin header; browsers are restricted to same-origin.
	conn, err := websocket.Accept(w, r, nil)
	if err != nil {
		h.Logger.Debug("websocket accept failed", "err", err, "remote", r.RemoteAddr)
		return
	}
	conn.SetReadLimit(h.ReadLimit)

	// The request context is not reliable after hijacking; use our own.
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	client := session.NewClient(h.SendBuffer, func(reason string) {
		code := websocket.StatusPolicyViolation
		if reason == "" {
			code = websocket.StatusNormalClosure
		}
		conn.Close(code, reason)
	})
	defer client.Close("")

	go h.writeLoop(ctx, conn, client)

	sess, ok := h.handshake(ctx, conn, client, r.RemoteAddr)
	if !ok {
		return
	}
	defer sess.Leave(client)

	for {
		typ, data, err := conn.Read(ctx)
		if err != nil {
			if websocket.CloseStatus(err) == -1 && !errors.Is(err, context.Canceled) {
				h.Logger.Debug("websocket read ended", "err", err, "user", client.UserID)
			}
			return
		}
		var e protocol.Envelope
		if typ != websocket.MessageText || json.Unmarshal(data, &e) != nil || e.Type == "" {
			h.writeDirect(ctx, conn, protocol.Error{Envelope: protocol.Envelope{Type: protocol.TypeError, V: protocol.Version},
				Code: protocol.ErrBadRequest, Message: "expected a JSON text message with a type"})
			continue
		}
		sess.Handle(ctx, client, e, data)
	}
}

func (h *Handler) handshake(ctx context.Context, conn *websocket.Conn, client *session.Client, remote string) (*session.Session, bool) {
	hctx, cancel := context.WithTimeout(ctx, h.HelloTimeout)
	defer cancel()
	typ, data, err := conn.Read(hctx)
	if err != nil {
		return nil, false
	}
	var hello protocol.Hello
	if typ != websocket.MessageText || json.Unmarshal(data, &hello) != nil || hello.Type != protocol.TypeHello {
		h.fail(ctx, conn, &protocol.Error{Envelope: protocol.Envelope{Type: protocol.TypeError, V: protocol.Version},
			Code: protocol.ErrBadRequest, Message: "first message must be hello"})
		return nil, false
	}
	sess, perr := h.Manager.Join(ctx, client, &hello)
	if perr != nil {
		h.Logger.Info("hello rejected", "session", hello.Session, "user", hello.UserName, "code", perr.Code, "remote", remote)
		h.fail(ctx, conn, perr)
		return nil, false
	}
	return sess, true
}

func (h *Handler) fail(ctx context.Context, conn *websocket.Conn, e *protocol.Error) {
	h.writeDirect(ctx, conn, e)
	conn.Close(websocket.StatusPolicyViolation, e.Code)
}

func (h *Handler) writeDirect(ctx context.Context, conn *websocket.Conn, v any) {
	b, err := json.Marshal(v)
	if err != nil {
		return
	}
	wctx, cancel := context.WithTimeout(ctx, h.WriteTimeout)
	defer cancel()
	_ = conn.Write(wctx, websocket.MessageText, b)
}

func (h *Handler) writeLoop(ctx context.Context, conn *websocket.Conn, c *session.Client) {
	for {
		select {
		case <-c.Done():
			return
		case <-ctx.Done():
			return
		case b := <-c.Outbox():
			wctx, cancel := context.WithTimeout(ctx, h.WriteTimeout)
			err := conn.Write(wctx, websocket.MessageText, b)
			cancel()
			if err != nil {
				c.Close("write failed")
				return
			}
		}
	}
}
