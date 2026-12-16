// Package httpapi wires the server's HTTP routes.
package httpapi

import (
	"encoding/json"
	"log/slog"
	"net/http"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/protocol"
)

// ProtocolVersion is the WebSocket protocol version spoken by this server (see docs/protocol.md).
const ProtocolVersion = protocol.Version

// Options configures the HTTP handler.
type Options struct {
	Version string
	Logger  *slog.Logger
	WS      http.Handler                          // serves GET /ws (optional)
	Blobs   interface{ Register(*http.ServeMux) } // registers /blobs routes (optional)
	// Packages registers /packages routes (plugin packages, optional).
	Packages interface{ Register(*http.ServeMux) }
}

// NewHandler returns the root HTTP handler.
func NewHandler(opts Options) http.Handler {
	if opts.Logger == nil {
		opts.Logger = slog.Default()
	}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", healthz(opts.Version))
	if opts.WS != nil {
		mux.Handle("GET /ws", opts.WS)
	}
	if opts.Blobs != nil {
		opts.Blobs.Register(mux)
	}
	if opts.Packages != nil {
		opts.Packages.Register(mux)
	}
	return logRequests(opts.Logger, mux)
}

type healthResponse struct {
	Status   string `json:"status"`
	Version  string `json:"version"`
	Protocol int    `json:"protocol"`
}

func healthz(version string) http.HandlerFunc {
	return func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.Header().Set("Cache-Control", "no-store")
		_ = json.NewEncoder(w).Encode(healthResponse{Status: "ok", Version: version, Protocol: ProtocolVersion})
	}
}

type statusRecorder struct {
	http.ResponseWriter
	status int
}

func (r *statusRecorder) WriteHeader(code int) {
	r.status = code
	r.ResponseWriter.WriteHeader(code)
}

// Unwrap lets http.ResponseController reach the underlying writer (needed for hijacking / flushing).
func (r *statusRecorder) Unwrap() http.ResponseWriter { return r.ResponseWriter }

func logRequests(logger *slog.Logger, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		start := time.Now()
		rec := &statusRecorder{ResponseWriter: w, status: http.StatusOK}
		next.ServeHTTP(rec, r)
		logger.Debug("http request",
			"method", r.Method, "path", r.URL.Path, "status", rec.status,
			"duration", time.Since(start), "remote", r.RemoteAddr)
	})
}
