package main

import (
	"flag"
	"fmt"
	"io/fs"
	"log"
	"net/http"
	"os"

	"cern-hpack/hpackctl/web"
)

func main() {
	configPath := flag.String("c", "/etc/hpackd.conf", "hpackd JSON configuration file")
	listen := flag.String("l", ":8088", "HTTP listen address")
	hpackd := flag.String("hpackd", "", "path to hpackd (default: same directory, PATH, or /usr/bin/hpackd)")
	flag.Parse()

	ctrl := newController(*configPath, *listen, findHpackd(*hpackd))
	mux := http.NewServeMux()
	mux.HandleFunc("/api/status", ctrl.handleStatus)
	mux.HandleFunc("/api/config", ctrl.handleConfig)
	mux.HandleFunc("/api/enable", ctrl.handleEnable)
	mux.HandleFunc("/api/disable", ctrl.handleEnable)
	mux.HandleFunc("/api/backup", ctrl.handleBackup)
	mux.HandleFunc("/api/sources", ctrl.handleSources)
	mux.HandleFunc("/api/sources/", ctrl.handleSources)
	mux.HandleFunc("/api/jobs", ctrl.handleJobs)
	mux.HandleFunc("/api/jobs/", ctrl.handleJobs)
	mux.HandleFunc("/api/archives", ctrl.handleArchives)
	mux.HandleFunc("/api/logs", ctrl.handleLogs)
	mux.HandleFunc("/api/events", ctrl.handleEvents)

	static, err := fs.Sub(web.FS, "static")
	if err != nil {
		log.Fatal(err)
	}
	mux.Handle("/", http.FileServer(http.FS(static)))

	fmt.Fprintf(os.Stderr, "hpackctl listening on %s (config %s)\n", *listen, *configPath)
	if err := http.ListenAndServe(*listen, mux); err != nil {
		log.Fatal(err)
	}
}
