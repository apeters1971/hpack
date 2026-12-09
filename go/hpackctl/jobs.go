package main

import (
	"bufio"
	"context"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

type Job struct {
	ID         string    `json:"id"`
	Source     string    `json:"source"`
	Kind       string    `json:"kind"`
	Phase      string    `json:"phase"`
	Percent    float64   `json:"percent"`
	FilesDone  int       `json:"files_done"`
	FilesTotal int       `json:"files_total"`
	BytesDone  uint64    `json:"bytes_done"`
	BytesTotal uint64    `json:"bytes_total"`
	StartedAt  time.Time `json:"started_at"`
	FinishedAt *time.Time `json:"finished_at,omitempty"`
	Status     string    `json:"status"`
	Command    string    `json:"command"`
	ExitCode   int       `json:"exit_code"`
	Error      string    `json:"error,omitempty"`
	Log        []string  `json:"log"`
}

type JobManager struct {
	mu      sync.Mutex
	seq     int
	jobs    []*Job
	running map[string]*runningJob
	hpackd  string
	notify  func()
}

type runningJob struct {
	cancel context.CancelFunc
}

func newJobManager(hpackd string) *JobManager {
	return &JobManager{
		jobs:    []*Job{},
		running: map[string]*runningJob{},
		hpackd:  hpackd,
	}
}

func (m *JobManager) snapshot() []Job {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]Job, len(m.jobs))
	for i, job := range m.jobs {
		out[i] = *job
		if len(out[i].Log) > 40 {
			out[i].Log = append([]string{}, out[i].Log[len(out[i].Log)-40:]...)
		}
	}
	return out
}

func (m *JobManager) active() []Job {
	out := []Job{}
	for _, job := range m.snapshot() {
		if job.Status == "running" {
			out = append(out, job)
		}
	}
	return out
}

func (m *JobManager) busy() bool {
	return len(m.active()) > 0
}

func (m *JobManager) get(id string) (Job, bool) {
	m.mu.Lock()
	defer m.mu.Unlock()
	for _, job := range m.jobs {
		if job.ID == id {
			cp := *job
			return cp, true
		}
	}
	return Job{}, false
}

func (m *JobManager) start(configPath, source string) (*Job, error) {
	if m.hpackd == "" {
		return nil, fmt.Errorf("hpackd binary not found")
	}
	if _, err := os.Stat(m.hpackd); err != nil {
		return nil, fmt.Errorf("hpackd binary not found: %s", m.hpackd)
	}

	m.mu.Lock()
	if len(m.running) > 0 {
		m.mu.Unlock()
		return nil, fmt.Errorf("a backup is already running")
	}
	m.seq++
	id := fmt.Sprintf("job-%d", m.seq)
	job := &Job{
		ID:        id,
		Source:    source,
		Kind:      "auto",
		Phase:     "Starting",
		Status:    "running",
		StartedAt: time.Now(),
		Log:       []string{},
	}
	args := []string{"-c", configPath, "--force"}
	if source != "" {
		args = append(args, "--source", source)
		job.Source = source
	} else {
		job.Source = "(all enabled sources)"
	}
	job.Command = m.hpackd + " " + joinArgs(args)
	m.jobs = append([]*Job{job}, m.jobs...)
	if len(m.jobs) > 50 {
		m.jobs = m.jobs[:50]
	}
	ctx, cancel := context.WithCancel(context.Background())
	m.running[id] = &runningJob{cancel: cancel}
	m.mu.Unlock()

	go m.run(ctx, job, args)
	return job, nil
}

func joinArgs(args []string) string {
	out := ""
	for i, arg := range args {
		if i > 0 {
			out += " "
		}
		if arg == "" || containsSpace(arg) {
			out += "'" + arg + "'"
		} else {
			out += arg
		}
	}
	return out
}

func containsSpace(s string) bool {
	for _, r := range s {
		if r == ' ' {
			return true
		}
	}
	return false
}

func (m *JobManager) run(ctx context.Context, job *Job, args []string) {
	cmd := exec.CommandContext(ctx, m.hpackd, args...)
	cmd.Env = os.Environ()
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		m.finish(job, 1, err.Error())
		return
	}
	stderr, err := cmd.StderrPipe()
	if err != nil {
		m.finish(job, 1, err.Error())
		return
	}
	if err := cmd.Start(); err != nil {
		m.finish(job, 1, err.Error())
		return
	}

	var wg sync.WaitGroup
	wg.Add(2)
	go func() { defer wg.Done(); m.consume(job, stdout) }()
	go func() { defer wg.Done(); m.consume(job, stderr) }()
	wg.Wait()

	err = cmd.Wait()
	exit := 0
	msg := ""
	if err != nil {
		if ee, ok := err.(*exec.ExitError); ok {
			exit = ee.ExitCode()
		} else {
			exit = 1
		}
		msg = err.Error()
	}
	m.finish(job, exit, msg)
}

func (m *JobManager) consume(job *Job, r io.Reader) {
	reader := bufio.NewReader(r)
	buf := make([]byte, 4096)
	for {
		n, err := reader.Read(buf)
		if n > 0 {
			for _, line := range splitProcessOutput(string(buf[:n])) {
				m.appendLog(job, line)
			}
		}
		if err != nil {
			return
		}
	}
}

func (m *JobManager) appendLog(job *Job, line string) {
	upd, isProgress := parseProgressLine(line)
	m.mu.Lock()
	job.Log = append(job.Log, line)
	if len(job.Log) > 200 {
		job.Log = job.Log[len(job.Log)-200:]
	}
	if isProgress {
		if upd.Phase != "" {
			job.Phase = upd.Phase
		}
		if upd.Percent > 0 {
			job.Percent = upd.Percent
		}
		if upd.FilesTotal > 0 {
			job.FilesDone = upd.FilesDone
			job.FilesTotal = upd.FilesTotal
		}
		if upd.BytesTotal > 0 {
			job.BytesDone = upd.BytesDone
			job.BytesTotal = upd.BytesTotal
		}
	} else {
		low := strings.ToLower(line)
		if strings.Contains(low, "starting full") {
			job.Kind = "full"
			job.Phase = "Full backup"
		} else if strings.Contains(low, "starting incremental") {
			job.Kind = "incremental"
			job.Phase = "Incremental backup"
		} else if strings.Contains(low, "completed") {
			job.Phase = "Completed"
			job.Percent = 100
		} else if strings.Contains(low, "failed") {
			job.Phase = "Failed"
		}
	}
	m.mu.Unlock()
	if m.notify != nil {
		m.notify()
	}
}

func (m *JobManager) finish(job *Job, exit int, errMsg string) {
	now := time.Now()
	m.mu.Lock()
	job.FinishedAt = &now
	job.ExitCode = exit
	job.Error = errMsg
	if exit == 0 {
		job.Status = "success"
		if job.Phase == "" || job.Phase == "Starting" {
			job.Phase = "Completed"
		}
		job.Percent = 100
	} else {
		job.Status = "failed"
		if job.Phase == "" {
			job.Phase = "Failed"
		}
	}
	delete(m.running, job.ID)
	m.mu.Unlock()
	if m.notify != nil {
		m.notify()
	}
}

func findHpackd(explicit string) string {
	if explicit != "" {
		return explicit
	}
	if exe, err := os.Executable(); err == nil {
		candidate := filepath.Join(filepath.Dir(exe), "hpackd")
		if _, err := os.Stat(candidate); err == nil {
			return candidate
		}
	}
	if path, err := exec.LookPath("hpackd"); err == nil {
		return path
	}
	if _, err := os.Stat("/usr/bin/hpackd"); err == nil {
		return "/usr/bin/hpackd"
	}
	return ""
}
