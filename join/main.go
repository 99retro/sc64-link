// sc64-link-join: play from an emulator, anywhere, in the room of a real Nintendo 64.
//
// The console's owner picks a game on the SC64 Link and gets a room code. Run this with that
// code: it connects out to the relay the Link is waiting on, and is then, on this machine,
// the netplay server your emulator talks to. Nothing to open on the router.
//
//	sc64-link-join ABC123
//
// Then, in the emulator's netplay window (RMG: Netplay), pick the server "SC64 Link ABC123"
// (or type ws://127.0.0.1:45000) and create a room with the same game.
//
// What the emulator sends to the three sockets of a netplay server travels to the Link as
// messages (firmware/src/server.cpp has the list), and the answers come back the same way.
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"net"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

// The project's relay; -relay names another (relay/worker.js runs on anyone's Cloudflare account).
var count = flag.Bool("count", false, "print how many messages go through the relay")

var relayURL = "wss://sc64-link-relay.udemyfreecourses.workers.dev"

const (
	lobbyPort = 45000 // where emulators look for a netplay server
	gamePort  = 45001 // what the Link's lobby says the game is on
)

// What goes out to the relay, in order, from whoever has something to say.
var out = make(chan []byte, 256)

func say(kind byte, body []byte) {
	out <- append([]byte{kind}, body...)
}

// The emulator's side: one lobby connection, one TCP connection and one UDP address at a time.
var (
	mu     sync.Mutex
	lobby  *websocket.Conn
	stream net.Conn
	udp    *net.UDPConn
	from   *net.UDPAddr
)

func main() {
	flag.StringVar(&relayURL, "relay", relayURL, "the relay the Link opened its room on")
	flag.Usage = func() {
		fmt.Fprintln(os.Stderr, "usage: sc64-link-join [-relay wss://...] ROOMCODE")
	}
	flag.Parse()
	code := strings.ToUpper(strings.TrimSpace(flag.Arg(0)))
	if code == "" {
		fmt.Print("Room code: ")
		line, _ := bufio.NewReader(os.Stdin).ReadString('\n')
		code = strings.ToUpper(strings.TrimSpace(line))
	}
	if err := run(code); err != nil {
		fmt.Fprintln(os.Stderr, "sc64-link-join:", err)
		if flag.NArg() == 0 { // started by a double click: keep the window
			fmt.Print("Press Enter to close.")
			bufio.NewReader(os.Stdin).ReadString('\n')
		}
		os.Exit(1)
	}
}

func run(code string) error {
	relay, answer, err := websocket.DefaultDialer.Dial(strings.TrimRight(relayURL, "/")+"/join/"+code, nil)
	if err != nil {
		switch {
		case answer == nil:
			return fmt.Errorf("could not reach the relay: %v", err)
		case answer.StatusCode == http.StatusNotFound:
			return fmt.Errorf("no room %s: check the code, and that the console is still waiting", code)
		case answer.StatusCode == http.StatusConflict:
			return fmt.Errorf("room %s is full", code)
		}
		return fmt.Errorf("the relay refused: %s", answer.Status)
	}
	defer relay.Close()

	// The emulator's doors, before anything is promised.
	tcp, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", gamePort))
	if err != nil {
		return fmt.Errorf("port %d is taken (another netplay server or sc64-link-join is running?): %v", gamePort, err)
	}
	if udp, err = net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: gamePort}); err != nil {
		return fmt.Errorf("port %d is taken: %v", gamePort, err)
	}
	web, err := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", lobbyPort))
	if err != nil {
		return fmt.Errorf("port %d is taken (another netplay server or sc64-link-join is running?): %v", lobbyPort, err)
	}
	name := "SC64 Link " + code
	go serveLobby(web)
	go serveStream(tcp)
	go serveDatagrams()
	go answerSearch(name)

	fmt.Printf("In room %s.\n", code)
	fmt.Printf("In your emulator's netplay window, pick the server \"%s\" (or type ws://127.0.0.1:%d)\n", name, lobbyPort)
	fmt.Println("and create a room with the same game the console is waiting with. Ctrl+C leaves.")

	var sent, received int // messages, for -count
	if *count {
		go func() {
			for range time.Tick(10 * time.Second) {
				fmt.Printf("messages in 10 s: %d sent, %d received\n", sent, received)
				sent, received = 0, 0
			}
		}()
	}
	go func() { // the one writer, and the keep-alive the relay answers by itself
		quiet := time.NewTicker(25 * time.Second)
		for {
			sent++
			select {
			case message := <-out:
				// Datagrams that are waiting behind this one go with it: fewer, larger messages.
				for more := true; more && message[0] == 'u' && len(message) < 4000; {
					select {
					case next := <-out:
						if next[0] == 'u' {
							message = append(message, next[1:]...)
						} else {
							relay.WriteMessage(websocket.BinaryMessage, message)
							message = next
						}
					default:
						more = false
					}
				}
				relay.WriteMessage(websocket.BinaryMessage, message)
			case <-quiet.C:
				relay.WriteMessage(websocket.TextMessage, []byte("ping"))
			}
		}
	}()

	for {
		kind, message, err := relay.ReadMessage()
		if err != nil {
			if websocket.IsCloseError(err, 4000) {
				return fmt.Errorf("the console left: the room is over")
			}
			return fmt.Errorf("the connection to the relay was lost: %v", err)
		}
		received++
		if kind != websocket.BinaryMessage || len(message) == 0 {
			continue
		}
		body := message[1:]
		mu.Lock()
		switch message[0] {
		case 'l':
			if lobby != nil {
				lobby.WriteMessage(websocket.TextMessage, body)
			}
		case 't':
			if stream != nil {
				stream.Write(body)
			}
		case 'u':
			for len(body) > 0 && int(body[0]) < len(body) {
				if from != nil {
					udp.WriteToUDP(body[1:1+body[0]], from)
				}
				body = body[1+body[0]:]
			}
		}
		mu.Unlock()
	}
}

// The lobby: JSON in text messages, passed on as they are.
func serveLobby(door net.Listener) {
	upgrade := websocket.Upgrader{CheckOrigin: func(*http.Request) bool { return true }}
	http.Serve(door, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		c, err := upgrade.Upgrade(w, r, nil)
		if err != nil {
			return
		}
		mu.Lock()
		if lobby != nil {
			lobby.Close()
		}
		lobby = c
		mu.Unlock()
		for {
			kind, message, err := c.ReadMessage()
			if err != nil {
				break
			}
			if kind == websocket.TextMessage {
				say('l', message)
			}
		}
		mu.Lock()
		if lobby == c {
			lobby = nil
			say('L', nil)
		}
		mu.Unlock()
		c.Close()
	}))
}

// The game's TCP connection: registration, settings and saves.
func serveStream(door net.Listener) {
	for {
		c, err := door.Accept()
		if err != nil {
			return
		}
		mu.Lock()
		if stream != nil {
			stream.Close()
		}
		stream = c
		mu.Unlock()
		go func() {
			part := make([]byte, 8000)
			for {
				n, err := c.Read(part)
				if n > 0 {
					say('t', part[:n])
				}
				if err != nil {
					break
				}
			}
			mu.Lock()
			if stream == c {
				stream = nil
				say('T', nil)
			}
			mu.Unlock()
			c.Close()
		}()
	}
}

// The game's datagrams: buttons, by controller read. Each travels with its length in front.
// An emulator that is short of buttons asks again every 5 ms, in the same words: over a
// relay the answer takes longer than that, so the same question is passed on once in a while.
func serveDatagrams() {
	packet := make([]byte, 256)
	var asked [4]string
	var askedAt [4]time.Time
	for {
		n, who, err := udp.ReadFromUDP(packet)
		if err != nil {
			return
		}
		if n == 0 || n > 255 {
			continue
		}
		mu.Lock()
		from = who
		mu.Unlock()
		if packet[0] == 2 && n >= 10 { // a request: player, registration, the read it is short of
			player, question := packet[1]&3, string(packet[:10])
			if asked[player] == question && time.Since(askedAt[player]) < 60*time.Millisecond {
				continue
			}
			asked[player], askedAt[player] = question, time.Now()
		}
		say('u', append([]byte{byte(n)}, packet[:n]...))
	}
}

// Emulators find netplay servers on their network by a broadcast to the lobby's port: one
// byte, 1, answered with {"name": "ws://address"}. This one is found on its own machine.
func answerSearch(name string) {
	search, err := net.ListenUDP("udp4", &net.UDPAddr{Port: lobbyPort})
	if err != nil {
		return // typing the address still works
	}
	here, _ := json.Marshal(map[string]string{name: fmt.Sprintf("ws://127.0.0.1:%d", lobbyPort)})
	ask := make([]byte, 16)
	for {
		n, who, err := search.ReadFromUDP(ask)
		if err != nil {
			return
		}
		if n >= 1 && ask[0] == 1 && who.IP.IsLoopback() || n >= 1 && ask[0] == 1 && isMine(who.IP) {
			search.WriteToUDP(here, who)
		}
	}
}

// Only this machine's own emulator is told: the room is not this network's to find.
func isMine(ip net.IP) bool {
	addresses, _ := net.InterfaceAddrs()
	for _, a := range addresses {
		if n, ok := a.(*net.IPNet); ok && n.IP.Equal(ip) {
			return true
		}
	}
	return false
}
