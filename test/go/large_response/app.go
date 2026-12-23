package main

import (
	"net/http"
	"unit.nginx.org/go"
)

var data = make([]byte, 32<<20)

func main() {
	http.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) { w.Write(data) })
	unit.ListenAndServe(":8080", nil)
}
