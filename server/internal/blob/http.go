package blob

import (
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"strconv"
	"strings"
)

// UploadOffsetHeader tells a client how many bytes of an unfinished range upload
// the server has (responses to HEAD/GET of a missing blob and to range PUTs).
const UploadOffsetHeader = "Upload-Offset"

// Authenticator resolves a bearer token to the session it grants access to.
type Authenticator interface {
	SessionForToken(token string) (session string, ok bool)
}

// Handler serves PUT/GET/HEAD <Prefix>/{hash} for the session of the bearer token.
type Handler struct {
	Store  *Store
	Auth   Authenticator
	Logger *slog.Logger
	Prefix string // "/blobs" when empty; plugin packages use "/packages"
}

// Register adds the blob routes to mux.
func (h *Handler) Register(mux *http.ServeMux) {
	prefix := h.Prefix
	if prefix == "" {
		prefix = "/blobs"
	}
	mux.HandleFunc("PUT "+prefix+"/{hash}", h.put)
	mux.HandleFunc("GET "+prefix+"/{hash}", h.get) // also serves HEAD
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
	if cr := r.Header.Get("Content-Range"); cr != "" {
		h.putRange(w, r, session, hash, cr)
		return
	}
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

// parseContentRange parses "bytes <first>-<last>/<total>".
func parseContentRange(v string) (first, last, total int64, err error) {
	spec, ok := strings.CutPrefix(v, "bytes ")
	if !ok {
		return 0, 0, 0, fmt.Errorf("bad Content-Range %q", v)
	}
	rng, tot, ok := strings.Cut(spec, "/")
	if !ok {
		return 0, 0, 0, fmt.Errorf("bad Content-Range %q", v)
	}
	a, b, ok := strings.Cut(rng, "-")
	if !ok {
		return 0, 0, 0, fmt.Errorf("bad Content-Range %q", v)
	}
	if first, err = strconv.ParseInt(a, 10, 64); err == nil {
		if last, err = strconv.ParseInt(b, 10, 64); err == nil {
			total, err = strconv.ParseInt(tot, 10, 64)
		}
	}
	if err != nil || first < 0 || last < first || last >= total {
		return 0, 0, 0, fmt.Errorf("bad Content-Range %q", v)
	}
	return first, last, total, nil
}

// putRange handles one piece of a resumable upload (PUT with Content-Range).
func (h *Handler) putRange(w http.ResponseWriter, r *http.Request, session, hash, cr string) {
	first, last, total, err := parseContentRange(cr)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	if r.ContentLength >= 0 && r.ContentLength != last-first+1 {
		http.Error(w, "Content-Length does not match Content-Range", http.StatusBadRequest)
		return
	}
	body := http.MaxBytesReader(w, r.Body, last-first+1)
	stored, complete, created, err := h.Store.PutRange(session, hash, first, total, body)
	w.Header().Set(UploadOffsetHeader, strconv.FormatInt(stored, 10))
	switch {
	case err == nil && complete && created:
		w.WriteHeader(http.StatusCreated)
	case err == nil && complete:
		w.WriteHeader(http.StatusOK)
	case err == nil:
		w.WriteHeader(http.StatusAccepted) // more to come
	case errors.Is(err, ErrBadOffset):
		http.Error(w, err.Error(), http.StatusConflict)
	case errors.Is(err, ErrInvalidKey):
		http.Error(w, err.Error(), http.StatusBadRequest)
	case errors.Is(err, ErrHashMismatch):
		http.Error(w, err.Error(), http.StatusUnprocessableEntity)
	case errors.Is(err, ErrTooLarge):
		http.Error(w, err.Error(), http.StatusRequestEntityTooLarge)
	default:
		// E.g. the connection dropped mid-piece: what arrived is kept (Upload-Offset).
		h.Logger.Warn("blob range upload failed", "session", session, "hash", hash, "err", err)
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
		if n := h.Store.PartialSize(session, hash); n > 0 {
			w.Header().Set(UploadOffsetHeader, strconv.FormatInt(n, 10))
		}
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
