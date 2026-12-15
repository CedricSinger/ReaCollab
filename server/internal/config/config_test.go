package config

import (
	"errors"
	"flag"
	"log/slog"
	"testing"
	"time"
)

func noEnv(string) string { return "" }

func envMap(m map[string]string) func(string) string {
	return func(k string) string { return m[k] }
}

func TestDefaults(t *testing.T) {
	cfg, err := Load(nil, noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if cfg != Defaults() {
		t.Fatalf("got %+v, want %+v", cfg, Defaults())
	}
}

func TestEnvOverridesDefaults(t *testing.T) {
	cfg, err := Load(nil, envMap(map[string]string{
		"REACOLLAB_LISTEN":        "127.0.0.1:9000",
		"REACOLLAB_DATA_DIR":      "/srv/reacollab",
		"REACOLLAB_MAX_BLOB_SIZE": "512MiB",
		"REACOLLAB_PLUGIN_TTL":    "1h30m",
		"REACOLLAB_LOG_LEVEL":     "debug",
	}))
	if err != nil {
		t.Fatal(err)
	}
	want := Config{
		Listen:      "127.0.0.1:9000",
		DataDir:     "/srv/reacollab",
		MaxBlobSize: 512 << 20,
		PluginTTL:   90 * time.Minute,
		LogLevel:    slog.LevelDebug,
	}
	if cfg != want {
		t.Fatalf("got %+v, want %+v", cfg, want)
	}
}

func TestFlagsOverrideEnv(t *testing.T) {
	cfg, err := Load([]string{"-listen", ":1234", "-log-level", "warn"},
		envMap(map[string]string{"REACOLLAB_LISTEN": ":9999", "REACOLLAB_LOG_LEVEL": "debug"}))
	if err != nil {
		t.Fatal(err)
	}
	if cfg.Listen != ":1234" || cfg.LogLevel != slog.LevelWarn {
		t.Fatalf("flags did not override env: %+v", cfg)
	}
}

func TestInvalidValues(t *testing.T) {
	cases := map[string]map[string]string{
		"blob size": {"REACOLLAB_MAX_BLOB_SIZE": "lots"},
		"ttl":       {"REACOLLAB_PLUGIN_TTL": "-5m"},
		"log level": {"REACOLLAB_LOG_LEVEL": "chatty"},
	}
	for name, env := range cases {
		t.Run(name, func(t *testing.T) {
			if _, err := Load(nil, envMap(env)); err == nil {
				t.Fatal("expected error")
			}
		})
	}
}

func TestHelpFlag(t *testing.T) {
	_, err := Load([]string{"-h"}, noEnv)
	if !errors.Is(err, flag.ErrHelp) {
		t.Fatalf("got %v, want flag.ErrHelp", err)
	}
}

func TestParseSize(t *testing.T) {
	ok := map[string]int64{
		"1":       1,
		"100B":    100,
		"1KiB":    1024,
		"1kb":     1000,
		"512MiB":  512 << 20,
		"2GiB":    2 << 30,
		"2 GiB":   2 << 30,
		"3G":      3 << 30,
		"1500 MB": 1_500_000_000,
	}
	for in, want := range ok {
		got, err := ParseSize(in)
		if err != nil || got != want {
			t.Errorf("ParseSize(%q) = %d, %v; want %d", in, got, err, want)
		}
	}
	for _, in := range []string{"", "0", "-1", "abc", "1.5GiB", "99999999999TiB"} {
		if _, err := ParseSize(in); err == nil {
			t.Errorf("ParseSize(%q): expected error", in)
		}
	}
}
