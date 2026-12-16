// Command reacollab-server is the self-hosted collaboration server for ReaCollab.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/CedricSinger/ReaCollab/server/internal/auth"
	"github.com/CedricSinger/ReaCollab/server/internal/blob"
	"github.com/CedricSinger/ReaCollab/server/internal/config"
	"github.com/CedricSinger/ReaCollab/server/internal/httpapi"
	"github.com/CedricSinger/ReaCollab/server/internal/oplog"
	"github.com/CedricSinger/ReaCollab/server/internal/session"
	"github.com/CedricSinger/ReaCollab/server/internal/ws"
)

// tokenTTL is the sliding lifetime of bearer tokens.
const tokenTTL = time.Hour

// version is set at build time via -ldflags "-X main.version=...".
var version = "dev"

func main() {
	if len(os.Args) > 1 && os.Args[1] == "healthcheck" {
		os.Exit(healthcheck(os.Args[2:]))
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := run(ctx, os.Args[1:], os.Getenv, nil); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			os.Exit(0)
		}
		fmt.Fprintln(os.Stderr, "reacollab-server:", err)
		os.Exit(1)
	}
}

// run starts the server and blocks until ctx is done. If ready is non-nil it
// is called with the bound address once the server accepts connections.
func run(ctx context.Context, args []string, getenv func(string) string, ready func(addr string)) error {
	cfg, err := config.Load(args, getenv)
	if err != nil {
		return err
	}

	logger := slog.New(slog.NewTextHandler(os.Stderr, &slog.HandlerOptions{Level: cfg.LogLevel}))
	slog.SetDefault(logger)

	if err := os.MkdirAll(cfg.DataDir, 0o750); err != nil {
		return fmt.Errorf("create data dir: %w", err)
	}

	store, err := oplog.Open(filepath.Join(cfg.DataDir, "reacollab.db"))
	if err != nil {
		return fmt.Errorf("open database: %w", err)
	}
	defer store.Close()

	blobs, err := blob.New(filepath.Join(cfg.DataDir, "blobs"), cfg.MaxBlobSize)
	if err != nil {
		return fmt.Errorf("open blob store: %w", err)
	}

	packages, err := blob.New(filepath.Join(cfg.DataDir, "packages"), cfg.MaxBlobSize)
	if err != nil {
		return fmt.Errorf("open package store: %w", err)
	}

	tokens := auth.NewTokens(tokenTTL, nil)
	manager := session.NewManager(store, blobs, tokens, logger, session.Options{
		CreatePassword: cfg.CreatePassword,
		PluginTTL:      cfg.PluginTTL,
		Packages:       packages,
		ServerVersion:  version,
	})

	srv := &http.Server{
		Addr: cfg.Listen,
		Handler: httpapi.NewHandler(httpapi.Options{
			Version:  version,
			Logger:   logger,
			WS:       &ws.Handler{Manager: manager, Logger: logger},
			Blobs:    &blob.Handler{Store: blobs, Auth: tokens, Logger: logger},
			Packages: &blob.Handler{Store: packages, Auth: tokens, Logger: logger, Prefix: "/packages"},
		}),
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       120 * time.Second,
		// No Read/WriteTimeout: WebSocket connections and blob transfers are long-lived.
	}

	ln, err := net.Listen("tcp", cfg.Listen)
	if err != nil {
		return err
	}

	go manager.Run(ctx)
	go cleanPartialUploads(ctx, blobs, logger)
	go cleanPackages(ctx, packages, cfg.PluginTTL, logger)

	errCh := make(chan error, 1)
	creation := "open to anyone who can reach the server"
	if cfg.CreatePassword != "" {
		creation = "requires REACOLLAB_CREATE_PASSWORD"
	}
	go func() {
		logger.Info("listening", "addr", ln.Addr().String(), "version", version, "data_dir", cfg.DataDir,
			"session_creation", creation)
		errCh <- srv.Serve(ln)
	}()
	if ready != nil {
		ready(ln.Addr().String())
	}

	select {
	case err := <-errCh:
		return err
	case <-ctx.Done():
	}

	logger.Info("shutting down")
	manager.CloseAll("server shutting down") // WebSockets are hijacked; Shutdown does not close them
	shutdownCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	if err := srv.Shutdown(shutdownCtx); err != nil {
		return err
	}
	if err := <-errCh; !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	return nil
}

// healthcheck queries /healthz on the local server. Used as the Docker
// HEALTHCHECK, since the runtime image contains no curl/wget.
func healthcheck(args []string) int {
	cfg, err := config.Load(args, os.Getenv)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	host, port, err := net.SplitHostPort(cfg.Listen)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	if ip := net.ParseIP(host); host == "" || (ip != nil && ip.IsUnspecified()) {
		host = "127.0.0.1"
	}
	client := &http.Client{Timeout: 3 * time.Second}
	resp, err := client.Get("http://" + net.JoinHostPort(host, port) + "/healthz")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		return 1
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		fmt.Fprintln(os.Stderr, "unhealthy:", resp.Status)
		return 1
	}
	return 0
}

// partialUploadTTL is how long an interrupted media upload can be resumed.
const partialUploadTTL = 24 * time.Hour

func cleanPartialUploads(ctx context.Context, blobs *blob.Store, logger *slog.Logger) {
	t := time.NewTicker(time.Hour)
	defer t.Stop()
	for {
		if n := blobs.CleanPartials(partialUploadTTL); n > 0 {
			logger.Info("removed unfinished uploads", "count", n)
		}
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}

// cleanPackages deletes plugin packages that were not picked up within ttl
// (also those left over from before a restart).
func cleanPackages(ctx context.Context, packages *blob.Store, ttl time.Duration, logger *slog.Logger) {
	t := time.NewTicker(10 * time.Minute)
	defer t.Stop()
	for {
		if n := packages.RemoveOlderThan(ttl); n > 0 {
			logger.Info("removed expired plugin packages", "count", n)
		}
		select {
		case <-ctx.Done():
			return
		case <-t.C:
		}
	}
}
