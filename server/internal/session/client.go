package session

import "sync"

// Client is one connected participant, independent of the transport. The
// transport drains Outbox() and calls Close's callback to drop the connection.
type Client struct {
	UserID string

	send    chan []byte
	done    chan struct{}
	once    sync.Once
	closeFn func(reason string)
}

// NewClient creates a client with an outgoing buffer of bufSize messages.
// closeFn is called once (in its own goroutine) when the client is closed;
// reason is "" for a normal close.
func NewClient(bufSize int, closeFn func(reason string)) *Client {
	return &Client{send: make(chan []byte, bufSize), done: make(chan struct{}), closeFn: closeFn}
}

// Outbox yields encoded messages to write, in order.
func (c *Client) Outbox() <-chan []byte { return c.send }

// Done is closed when the client is closed.
func (c *Client) Done() <-chan struct{} { return c.done }

// Close closes the client once.
func (c *Client) Close(reason string) {
	c.once.Do(func() {
		close(c.done)
		if c.closeFn != nil {
			go c.closeFn(reason)
		}
	})
}

// enqueue queues a message without blocking. A client whose buffer is full is
// too slow to keep up and gets disconnected; it will resync on reconnect.
func (c *Client) enqueue(b []byte) {
	select {
	case <-c.done:
	case c.send <- b:
	default:
		c.Close("send buffer overflow")
	}
}
