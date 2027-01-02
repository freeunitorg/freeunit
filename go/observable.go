/*
 * Copyright (C) NGINX, Inc.
 */

package unit

import (
	"sync"
)

// observable counts events, so that an event which comes between the read of
// the count and the wait is not lost.
type observable struct {
	sync.Mutex
	cond  *sync.Cond
	count uint64
}

func (o *observable) current() uint64 {
	o.Lock()
	defer o.Unlock()

	return o.count
}

// wait returns when an event came after current() returned seen.
func (o *observable) wait(seen uint64) {
	o.Lock()
	defer o.Unlock()

	if o.cond == nil {
		o.cond = sync.NewCond(&o.Mutex)
	}

	for o.count == seen {
		o.cond.Wait()
	}
}

func (o *observable) notify() {
	o.Lock()
	defer o.Unlock()

	o.count++

	if o.cond != nil {
		o.cond.Broadcast()
	}
}
