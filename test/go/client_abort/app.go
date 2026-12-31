package main

import (
	"io"
	"log"
	"net/http"
	"time"
	"unit.nginx.org/go"
)

func handler(w http.ResponseWriter, r *http.Request) {
	path := r.URL.Path
	ctx := r.Context()

	io.WriteString(w, "data: hello\n\n")

	switch path {
	case "/quiet":
		select {
		case <-ctx.Done():
		case <-time.After(20 * time.Second):
		}

		log.Printf("%s context: %v", path, ctx.Err())

	case "/noisy":
		for i := 0; i < 400 && ctx.Err() == nil; i++ {
			io.WriteString(w, "data: tick\n\n")
			time.Sleep(50 * time.Millisecond)
		}

		log.Printf("%s context: %v", path, ctx.Err())

	case "/slow":
		// A client that still reads must get all of this.
		time.Sleep(time.Second)

		log.Printf("%s context: %v", path, ctx.Err())

	case "/outlive":
		// The work goes on after the handler returns.
		go func() {
			time.Sleep(time.Second)

			log.Printf("%s context: %v", path, ctx.Err())
		}()
	}

	io.WriteString(w, "data: end\n\n")
}

func main() {
	http.HandleFunc("/", handler)
	unit.ListenAndServe(":8080", nil)
}
