// recoverytest: SPEC §6.5.5 failure recovery. Starts 2 workers and a control plane, runs a baseline job,
// then runs the same job and `kill -9`s worker 0 --kill-ms after the POST; a supervisor restarts it at once.
// Prints one JSON line: baseline/failure job wall time, retries, correctness vs the V2 golden, restart time.
//
//	recoverytest [--transport grpc|http-json|uds] [--worker-bin bin/simworker] [--cp-bin bin/controlplane]
//	             [--strategies 480 --bars 150000 --chunk 10] [--threads 4] [--kill-ms 300]
//
// --worker-bin / --cp-bin may be any language's executable (or run_*.sh wrapper) taking the SPEC flags.
// It only kills the PIDs it started.
package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

var started []*proc // every child we exec'd; cleanup kills only these

func cleanup() {
	for _, p := range started {
		p.kill()
	}
}

type proc struct {
	cmd     *exec.Cmd
	readyNs int64
	exited  chan struct{}
}

// start execs bin and waits for a stdout line starting with READY.
func start(bin string, args ...string) (*proc, error) {
	cmd := exec.Command(bin, args...)
	cmd.Stderr = os.Stderr
	out, err := cmd.StdoutPipe()
	if err != nil {
		return nil, err
	}
	t0 := time.Now()
	if err := cmd.Start(); err != nil {
		return nil, err
	}
	p := &proc{cmd: cmd, exited: make(chan struct{})}
	started = append(started, p)
	ready := make(chan struct{})
	go func() {
		sc := bufio.NewScanner(out)
		once := false
		for sc.Scan() {
			if !once && strings.HasPrefix(sc.Text(), "READY") {
				once = true
				p.readyNs = time.Since(t0).Nanoseconds()
				close(ready)
			}
		}
		cmd.Wait()
		close(p.exited)
	}()
	select {
	case <-ready:
		return p, nil
	case <-p.exited:
		return nil, fmt.Errorf("%s exited before READY", bin)
	case <-time.After(30 * time.Second):
		cmd.Process.Kill()
		return nil, fmt.Errorf("%s: no READY within 30 s", bin)
	}
}

func (p *proc) kill() {
	p.cmd.Process.Signal(syscall.SIGKILL)
	<-p.exited
}

type jobResult struct {
	TotalTrades    int    `json:"total_trades"`
	SumEquityBits  string `json:"sum_equity_bits"`
	StrategiesHash uint32 `json:"strategies_hash"`
	Retries        int    `json:"retries"`
	Tasks          int    `json:"tasks"`
}

func postJob(url string, body []byte) (jobResult, int64, error) {
	t0 := time.Now()
	resp, err := http.Post(url, "application/json", bytes.NewReader(body))
	if err != nil {
		return jobResult{}, 0, err
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(resp.Body)
	wall := time.Since(t0).Nanoseconds()
	if resp.StatusCode != 200 {
		return jobResult{}, wall, fmt.Errorf("http %d: %.300s", resp.StatusCode, b)
	}
	var r jobResult
	return r, wall, json.Unmarshal(b, &r)
}

func main() {
	self, _ := os.Executable()
	binDir := filepath.Dir(self)
	root := filepath.Join(binDir, "..", "..", "..")
	transport := flag.String("transport", "grpc", "grpc | http-json | uds")
	workerBin := flag.String("worker-bin", filepath.Join(binDir, "simworker"), "simworker executable")
	cpBin := flag.String("cp-bin", filepath.Join(binDir, "controlplane"), "controlplane executable")
	strategies := flag.Int("strategies", 480, "S")
	bars := flag.Int("bars", 150000, "B")
	chunk := flag.Int("chunk", 10, "strategies per task")
	threads := flag.Int("threads", 4, "threads per worker")
	killMs := flag.Int("kill-ms", 300, "kill worker 0 this long after the failure-run POST")
	cpPort := flag.Int("cp-port", 8314, "control plane port")
	basePort := flag.Int("worker-port", 50071, "first worker port (grpc/http-json)")
	flag.Parse()

	golden := filepath.Join(root, "expected", "v2", fmt.Sprintf("default_S%d_B%d.json", *strategies, *bars))
	gb, err := os.ReadFile(golden)
	must(err)
	var want jobResult
	must(json.Unmarshal(gb, &want))

	tmp, err := os.MkdirTemp("", "recoverytest")
	must(err)
	defer os.RemoveAll(tmp) // shortcut: skipped when must() exits early; leaves only a temp dir of sockets
	var wargs [2][]string
	var urls []string
	for i := range wargs {
		a := []string{"--transport", *transport, "--threads", fmt.Sprint(*threads)}
		switch *transport {
		case "grpc", "http-json":
			addr := fmt.Sprintf("127.0.0.1:%d", *basePort+i)
			a = append(a, "--listen", addr)
			scheme := map[string]string{"grpc": "grpc", "http-json": "http"}[*transport]
			urls = append(urls, fmt.Sprintf("%s://%s?threads=%d", scheme, addr, *threads))
		case "uds":
			sock := filepath.Join(tmp, fmt.Sprintf("w%d.sock", i))
			a = append(a, "--socket", sock)
			urls = append(urls, fmt.Sprintf("uds://%s?threads=%d", sock, *threads))
		default:
			must(fmt.Errorf("unsupported transport %s", *transport))
		}
		wargs[i] = a
	}

	var workers [2]*proc
	defer cleanup()
	for i := range workers {
		workers[i], err = start(*workerBin, wargs[i]...)
		must(err)
	}
	_, err = start(*cpBin, "--port", fmt.Sprint(*cpPort), "--workers", strings.Join(urls, ","))
	must(err)

	jobURL := fmt.Sprintf("http://127.0.0.1:%d/jobs", *cpPort)
	body := fmt.Appendf(nil, `{"strategies":%d,"bars":%d,"dataset":"default","chunk":%d,"ship_data":false}`, *strategies, *bars, *chunk)
	check := func(r jobResult) bool {
		return r.TotalTrades == want.TotalTrades && r.SumEquityBits == want.SumEquityBits && r.StrategiesHash == want.StrategiesHash
	}
	// warm-up (workers generate and cache the dataset), then the baseline
	_, _, err = postJob(jobURL, body)
	must(err)
	base, baseNs, err := postJob(jobURL, body)
	must(err)

	type jobOut struct {
		r    jobResult
		wall int64
		err  error
	}
	done := make(chan jobOut, 1)
	go func() { r, w, err := postJob(jobURL, body); done <- jobOut{r, w, err} }()
	time.Sleep(time.Duration(*killMs) * time.Millisecond)
	var restartNs int64
	finishedBeforeKill := false
	select {
	case <-workers[0].exited:
		must(fmt.Errorf("worker 0 exited by itself"))
	default:
	}
	select {
	case o := <-done:
		finishedBeforeKill = true
		done <- o
	default:
	}
	workers[0].kill()
	// supervisor: restart immediately; restart time = exec -> READY
	workers[0], err = start(*workerBin, wargs[0]...)
	must(err)
	restartNs = workers[0].readyNs
	o := <-done
	must(o.err)

	fmt.Printf(`{"transport":%q,"strategies":%d,"bars":%d,"chunk":%d,"threads_per_worker":%d,"kill_ms":%d,`+
		`"baseline_ns":%d,"baseline_correct":%t,"baseline_retries":%d,"failure_ns":%d,"failure_correct":%t,`+
		`"failure_retries":%d,"finished_before_kill":%t,"worker_restart_ready_ns":%d,"tasks":%d}`+"\n",
		*transport, *strategies, *bars, *chunk, *threads, *killMs, baseNs, check(base), base.Retries,
		o.wall, check(o.r), o.r.Retries, finishedBeforeKill, restartNs, o.r.Tasks)
	if !check(base) || !check(o.r) {
		cleanup()
		os.Exit(2)
	}
}

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "recoverytest:", err)
		cleanup()
		os.Exit(1)
	}
}
