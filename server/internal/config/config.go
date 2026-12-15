// Package config loads server configuration from flags and REACOLLAB_* environment variables.
// Precedence: command-line flag > environment variable > default.
package config

import (
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"strconv"
	"strings"
	"time"
)

// Config holds all server settings.
type Config struct {
	Listen      string        // REACOLLAB_LISTEN
	DataDir     string        // REACOLLAB_DATA_DIR
	MaxBlobSize int64         // REACOLLAB_MAX_BLOB_SIZE (bytes; accepts KiB/MiB/GiB suffixes)
	PluginTTL   time.Duration // REACOLLAB_PLUGIN_TTL
	LogLevel    slog.Level    // REACOLLAB_LOG_LEVEL
	// CreatePassword, if set, is required to create new sessions (REACOLLAB_CREATE_PASSWORD).
	CreatePassword string
}

// Defaults returns the default configuration.
func Defaults() Config {
	return Config{
		Listen:      ":8740",
		DataDir:     "./data",
		MaxBlobSize: 2 << 30, // 2 GiB
		PluginTTL:   24 * time.Hour,
		LogLevel:    slog.LevelInfo,
	}
}

// Load parses args (without the program name) and looks up environment
// variables via getenv. It returns flag.ErrHelp if -h/-help was requested.
func Load(args []string, getenv func(string) string) (Config, error) {
	cfg := Defaults()

	env := func(key, def string) string {
		if v := strings.TrimSpace(getenv(key)); v != "" {
			return v
		}
		return def
	}

	fs := flag.NewFlagSet("reacollab-server", flag.ContinueOnError)
	listen := fs.String("listen", env("REACOLLAB_LISTEN", cfg.Listen), "listen address (env REACOLLAB_LISTEN)")
	dataDir := fs.String("data-dir", env("REACOLLAB_DATA_DIR", cfg.DataDir), "data directory (env REACOLLAB_DATA_DIR)")
	maxBlob := fs.String("max-blob-size", env("REACOLLAB_MAX_BLOB_SIZE", "2GiB"), "maximum blob size, e.g. 512MiB (env REACOLLAB_MAX_BLOB_SIZE)")
	pluginTTL := fs.String("plugin-ttl", env("REACOLLAB_PLUGIN_TTL", cfg.PluginTTL.String()), "lifetime of plugin packages on the server (env REACOLLAB_PLUGIN_TTL)")
	logLevel := fs.String("log-level", env("REACOLLAB_LOG_LEVEL", "info"), "debug|info|warn|error (env REACOLLAB_LOG_LEVEL)")
	// Deliberately env-only: secrets on the command line are visible in process lists.
	cfg.CreatePassword = getenv("REACOLLAB_CREATE_PASSWORD")

	if err := fs.Parse(args); err != nil {
		return Config{}, err
	}
	if fs.NArg() > 0 {
		return Config{}, fmt.Errorf("unexpected arguments: %v", fs.Args())
	}

	var errs []error
	cfg.Listen = *listen
	cfg.DataDir = *dataDir

	if n, err := ParseSize(*maxBlob); err != nil {
		errs = append(errs, fmt.Errorf("max blob size: %w", err))
	} else {
		cfg.MaxBlobSize = n
	}

	if d, err := time.ParseDuration(*pluginTTL); err != nil || d <= 0 {
		errs = append(errs, fmt.Errorf("plugin ttl: invalid duration %q", *pluginTTL))
	} else {
		cfg.PluginTTL = d
	}

	if err := cfg.LogLevel.UnmarshalText([]byte(*logLevel)); err != nil {
		errs = append(errs, fmt.Errorf("log level: %w", err))
	}

	if cfg.Listen == "" {
		errs = append(errs, errors.New("listen address must not be empty"))
	}
	if cfg.DataDir == "" {
		errs = append(errs, errors.New("data dir must not be empty"))
	}

	if len(errs) > 0 {
		return Config{}, errors.Join(errs...)
	}
	return cfg, nil
}

var sizeUnits = []struct {
	suffix string
	mult   int64
}{
	// Longest suffixes first so "KiB" is not matched as "B".
	{"KiB", 1 << 10}, {"MiB", 1 << 20}, {"GiB", 1 << 30}, {"TiB", 1 << 40},
	{"KB", 1000}, {"MB", 1000 * 1000}, {"GB", 1000 * 1000 * 1000},
	{"K", 1 << 10}, {"M", 1 << 20}, {"G", 1 << 30},
	{"B", 1},
}

// ParseSize parses a positive byte size such as "1048576", "512MiB" or "2GiB".
func ParseSize(s string) (int64, error) {
	orig := s
	s = strings.TrimSpace(s)
	mult := int64(1)
	for _, u := range sizeUnits {
		if strings.HasSuffix(strings.ToUpper(s), strings.ToUpper(u.suffix)) {
			s = strings.TrimSpace(s[:len(s)-len(u.suffix)])
			mult = u.mult
			break
		}
	}
	n, err := strconv.ParseInt(s, 10, 64)
	if err != nil || n <= 0 {
		return 0, fmt.Errorf("invalid size %q", orig)
	}
	if n > (1<<63-1)/mult {
		return 0, fmt.Errorf("size %q overflows", orig)
	}
	return n * mult, nil
}
