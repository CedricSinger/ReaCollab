package blob

import (
	"errors"
	"log/slog"
	"net/http"
	"strings"
)

// Authenticator resolves a bearer token to the session it grants access to.
type Authenticator interface {
	SessionForToken(token string) (session string, ok bool)
}

// Handler serves PUT/GET/HEAD /blobs/{hash} for the session of the bearer token.
type Handler struct {
	Store  *Store
	Auth   Authenticator
	Logger *slog.Logger
}

// Register adds the blob routes to mux.
func (h *Handler) Register(mux *http.ServeMux) {
	mux.HandleFunc("PUT /blobs/{hash}", h.put)
	mux.HandleFunc("GET /blobs/{hash}", h.get) // also serves HEAD
}

func (h *Handler) session(w http.ResponseWriter, r *http.Request) (string, bool) {
	token, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if ok {
		if s, ok := h.Auth.SessionForToken(strings.TrimSpace(token)); ok {
			return s, true
		}
	}
	w.Header().Set("WWW-Authenticate", `Bearer realm="reacollab"`)
	http.Error(w, "unauthorized", http.StatusUnauthorized)
	return "", false
}

func (h *Handler) put(w http.ResponseWriter, r *http.Request) {
	session, ok := h.session(w, r)
	if !ok {
		return
	}
	hash := r.PathValue("hash")
	if r.ContentLength > h.Store.MaxSize() {
		http.Error(w, ErrTooLarge.Error(), http.StatusRequestEntityTooLarge)
		return
	}
	created, err := h.Store.Put(session, hash, r.Body)
	switch {
	case err == nil && created:
		w.WriteHeader(http.StatusCreated)
	case err == nil:
		w.WriteHeader(http.StatusOK)
	case errors.Is(err, ErrInvalidKey):
		http.Error(w, err.Error(), http.StatusBadRequest)
	case errors.Is(err, ErrHashMismatch):
		http.Error(w, err.Error(), http.StatusUnprocessableEntity)
	case errors.Is(err, ErrTooLarge):
		http.Error(w, err.Error(), http.StatusRequestEntityTooLarge)
	default:
		h.Logger.Error("blob upload failed", "session", session, "hash", hash, "err", err)
		http.Error(w, "upload failed", http.StatusInternalServerError)
	}
}

func (h *Handler) get(w http.ResponseWriter, r *http.Request) {
	session, ok := h.session(w, r)
	if !ok {
		return
	}
	hash := r.PathValue("hash")
	f, err := h.Store.Open(session, hash)
	switch {
	case errors.Is(err, ErrInvalidKey):
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	case errors.Is(err, ErrNotFound):
		http.Error(w, "not found", http.StatusNotFound)
		return
	case err != nil:
		h.Logger.Error("blob open failed", "session", session, "hash", hash, "err", err)
		http.Error(w, "read failed", http.StatusInternalServerError)
		return
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		http.Error(w, "read failed", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("ETag", `"`+hash+`"`)
	w.Header().Set("Cache-Control", "private, max-age=31536000, immutable")
	// ServeContent handles HEAD, Range (resumable downloads) and If-None-Match.
	http.ServeContent(w, r, "", st.ModTime(), f)
}
