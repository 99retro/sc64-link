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
//
// The relay's room can be far from both ends. When the relay gives a pass to a TURN server,
// this side and the Link each take an allocation there and the game's datagrams go that way,
// over UDP; the room stays for everything else, and for the datagrams when that way is quiet.
// And when the two can reach each other with nobody between (the same network, or routers
// that let it happen), the datagrams go straight.
package main

import (
	"bufio"
	"crypto/rand"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"net"
	"net/http"
	"os"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"
	"github.com/pion/turn/v4"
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
				mu.Lock()
				fmt.Printf("messages in 10 s: %d sent, %d received; console reads handed on %d, held %d, stamps %d, slack %v; the console's reads took <44 ms: %d, <60 ms: %d, more: %d\n", sent, received, released, len(held), lateCount, lastSlack, cadence[0], cadence[1], cadence[2])
				mu.Unlock()
				sent, received = 0, 0
			}
		}()
	}
	relay.WriteMessage(websocket.TextMessage, []byte("turn")) // a pass to a TURN server, if this relay gives them
	go func() {                                               // the one writer, and the keep-alive the relay answers by itself
		quiet := time.NewTicker(25 * time.Second)
		for {
			sent++
			select {
			case message := <-out:
				// Datagrams that are waiting behind this one go with it: fewer, larger messages.
				send := directWay()
				most := 4000
				if send != nil {
					most = 1100 // one UDP packet
				}
				for more := true; more && message[0] == 'u' && len(message) < most; {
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
				if send != nil && message[0] == 'u' {
					send(message[1:])
					continue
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
		if kind == websocket.TextMessage {
			var words struct{ Relay, Server, Username, Credential string }
			if json.Unmarshal(message, &words) == nil && words.Relay == "turn" && words.Username != "" {
				go allocate(words.Server, words.Username, words.Credential)
			}
		}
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
			batch(body)
		case 'a':
			if len(body) >= 6 {
				linkAt = address(body)
				linkHears, linkHeard = false, time.Time{}
				linkTries, linkStraight, linkHearsStraight, linkHeardStraight = nil, nil, false, time.Time{}
				if len(body) >= 26 {
					linkTries = []*net.UDPAddr{address(body[6:]), address(body[12:])}
					linkToken = append([]byte(nil), body[18:26]...)
				}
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

// Playout. The console's buttons reach this machine unevenly (the Link's own connection
// jitters, a Starlink one by tens of milliseconds) and an emulator fed unevenly plays
// unevenly: it runs while it has them and stops when it has not. The Link stamps the console's
// reads with its clock (a datagram of its own kind, 0xC5), so the console's buttons are handed on here at the console's
// pace, as much later than that clock as nearly all of the last few hundred arrivals.
// Without stamps (an older Link) everything is handed on as it comes.
var (
	released              uint32   // the console's reads handed on: its buttons for reads below this
	clocked               bool     // stamps are coming
	held                  [][]byte // the console's buttons, waiting for their time
	start                 = time.Now()
	lates                 [300]float64
	lateCount             int
	lastDue               time.Duration
	lastSlack             time.Duration
	lastReads, lastLinkMs uint32
	cadence               [3]int // the console's reads by the time each took: under 44 ms, under 60, more
)

const (
	leastSlack = 15 * time.Millisecond
	mostSlack  = 250 * time.Millisecond
)

// With mu held: a datagram from the Link, now or when its time comes.
func hand(d []byte) {
	if clocked && len(d) >= 5 && (d[0] == 1 || d[0] == 3) && d[1]&3 == 0 { // the console's (player 1) buttons
		held = append(held, d)
		flush()
		return
	}
	if from != nil {
		udp.WriteToUDP(d, from)
	}
}

// With mu held: what is due, in the order it came.
func flush() {
	kept := held[:0]
	for _, d := range held {
		last := uint32(0)
		for i := 0; i < int(d[4]) && 5+i*9+4 <= len(d); i++ {
			last = binary.BigEndian.Uint32(d[5+i*9:])
		}
		if last < released {
			if from != nil {
				udp.WriteToUDP(d, from)
			}
		} else {
			kept = append(kept, d)
		}
	}
	held = kept
}

// With mu held: the console had done this many reads at that moment of the Link's clock.
func stamped(reads, linkMs uint32) {
	arrived := float64(time.Since(start)) / float64(time.Millisecond)
	lates[lateCount%len(lates)] = arrived - float64(linkMs) // the clocks' difference plus the way here
	lateCount++
	n := min(lateCount, len(lates))
	sorted := append([]float64(nil), lates[:n]...)
	sort.Float64s(sorted)
	// As late as nearly all of them, not as the one that got stuck: that one makes a hitch
	// once, and waiting for its like would make every button of the other player later.
	least, most := sorted[0], sorted[n*95/100]
	slack := time.Duration((most-least)*float64(time.Millisecond)) + 5*time.Millisecond
	slack = max(leastSlack, min(mostSlack, slack))
	lastSlack = slack
	due := time.Duration((float64(linkMs)+least)*float64(time.Millisecond)) + slack
	if due < lastDue { // never back in time
		due = lastDue
	}
	lastDue = due
	if clocked && reads > lastReads && reads-lastReads < 10 { // for -count: how evenly the console itself reads
		each := float64(linkMs-lastLinkMs) / float64(reads-lastReads)
		switch {
		case each < 44:
			cadence[0] += int(reads - lastReads)
		case each < 60:
			cadence[1] += int(reads - lastReads)
		default:
			cadence[2] += int(reads - lastReads)
		}
	}
	lastReads, lastLinkMs = reads, linkMs
	if !clocked { // from now on the console's buttons wait for their stamp
		clocked = true
		released = reads
	}
	time.AfterFunc(due-time.Since(start), func() {
		mu.Lock()
		if reads > released {
			released = reads
			flush()
		}
		mu.Unlock()
	})
}

// With mu held: datagrams from the Link, by either way, each behind its length.
func batch(body []byte) {
	for len(body) > 0 && int(body[0]) < len(body) {
		d := append([]byte(nil), body[1:1+body[0]]...)
		switch {
		case len(d) >= 9 && d[0] == 0xC5: // the console's clock, not for the emulator
			stamped(binary.BigEndian.Uint32(d[1:]), binary.BigEndian.Uint32(d[5:]))
		case len(d) >= 2 && d[0] == 0xC6: // whether the Link hears this side: over TURN, straight
			linkHears, linkHearsStraight = d[1]&1 != 0, d[1]&2 != 0
		default:
			hand(d)
		}
		body = body[1+body[0]:]
	}
}

// The ways that are not the room (see the top of the file, and firmware/src/turn.cpp for the
// Link's end). One socket for both: the TURN server's packets, and the Link's when it comes
// straight, which begin with eight bytes only the two of us know.
var (
	socket    net.PacketConn // this side's, to the TURN server and to the Link
	relayed   net.PacketConn // this side's allocation
	linkAt    *net.UDPAddr   // the Link's
	linkHears bool           // the Link said it hears this side that way
	linkHeard time.Time      // the last thing from the Link that way

	linkTries         []*net.UDPAddr // straight: where the Link said to try,
	linkStraight      *net.UDPAddr   // where it was heard from,
	linkToken, token  []byte         // what goes in front of what is sent to it, and of what comes
	linkHearsStraight bool
	linkHeardStraight time.Time
)

func address(six []byte) *net.UDPAddr {
	return &net.UDPAddr{IP: net.IP(append([]byte(nil), six[:4]...)), Port: int(binary.BigEndian.Uint16(six[4:]))}
}

func six(a *net.UDPAddr) []byte {
	ip := a.IP.To4()
	if ip == nil {
		ip = net.IPv4zero.To4()
	}
	return append(append([]byte(nil), ip...), byte(a.Port>>8), byte(a.Port))
}

// 2: straight to the Link, 1: over TURN, 0: through the room. With mu held.
func way() int {
	switch {
	case relayed == nil || linkAt == nil:
		return 0
	case linkStraight != nil && linkHearsStraight && time.Since(linkHeardStraight) < 3*time.Second:
		return 2
	case linkHears && time.Since(linkHeard) < 3*time.Second:
		return 1
	}
	return 0
}

// How to send datagrams to the Link without the room, or nil.
func directWay() func([]byte) {
	mu.Lock()
	defer mu.Unlock()
	switch way() {
	case 2:
		to, front := linkStraight, linkToken
		return func(b []byte) { socket.WriteTo(append(append([]byte(nil), front...), b...), to) }
	case 1:
		conn, to := relayed, linkAt
		return func(b []byte) { conn.WriteTo(b, to) }
	}
	return nil
}

func allocate(server, username, credential string) {
	conn, err := net.ListenPacket("udp4", "0.0.0.0:0")
	if err != nil {
		return
	}
	at, err := net.ResolveUDPAddr("udp4", server)
	if err != nil {
		return
	}
	client, err := turn.NewClient(&turn.ClientConfig{STUNServerAddr: server, TURNServerAddr: server, Conn: conn, Username: username, Password: credential})
	if err != nil {
		return
	}
	mine := make([]byte, 8)
	rand.Read(mine)
	mu.Lock()
	socket, token = conn, mine
	mu.Unlock()
	go func() { // the socket's packets: the server's to the TURN client, the Link's own to the game
		packet := make([]byte, 1600)
		for {
			n, from, err := conn.ReadFrom(packet)
			if err != nil {
				return
			}
			who, _ := from.(*net.UDPAddr)
			if who != nil && who.IP.Equal(at.IP) && who.Port == at.Port {
				client.HandleInbound(packet[:n], from)
				continue
			}
			mu.Lock()
			if who != nil && n > 8 && linkToken != nil && string(packet[:8]) == string(token) {
				linkStraight, linkHeardStraight = who, time.Now()
				batch(packet[8:n])
			}
			mu.Unlock()
		}
	}()
	allocation, err := client.Allocate()
	if err != nil {
		fmt.Println("No shorter way to the console (TURN):", err, "- playing through the relay.")
		return
	}
	outside := &net.UDPAddr{IP: net.IPv4zero}
	if seen, err := client.SendBindingRequest(); err == nil {
		outside, _ = seen.(*net.UDPAddr)
	}
	local := &net.UDPAddr{IP: net.IPv4zero, Port: conn.LocalAddr().(*net.UDPAddr).Port}
	if route, err := net.Dial("udp4", server); err == nil { // (nothing is sent: only which of this machine's addresses leads out)
		local.IP = route.LocalAddr().(*net.UDPAddr).IP
		route.Close()
	}
	mu.Lock()
	relayed = allocation
	mu.Unlock()
	say('a', append(append(append(six(allocation.LocalAddr().(*net.UDPAddr)), six(outside)...), six(local)...), mine...))
	go func() { // twice a second, by each way: here, and how the Link is heard (the first ones open the ways)
		was := 0
		for range time.Tick(500 * time.Millisecond) {
			mu.Lock()
			to, tries, front, heardFrom := linkAt, linkTries, linkToken, linkStraight
			probe := []byte{2, 0xC6, 0}
			if time.Since(linkHeard) < 3*time.Second {
				probe[2] |= 1
			}
			if time.Since(linkHeardStraight) < 3*time.Second {
				probe[2] |= 2
			}
			now := way()
			mu.Unlock()
			if to == nil {
				continue
			}
			allocation.WriteTo(probe, to)
			if heardFrom != nil {
				tries = append(append([]*net.UDPAddr(nil), tries...), heardFrom)
			}
			for _, try := range tries {
				if !try.IP.IsUnspecified() {
					conn.WriteTo(append(append([]byte(nil), front...), probe...), try)
				}
			}
			if now != was {
				was = now
				fmt.Println([]string{"Playing through the relay.", "Playing by the shorter way (TURN).", "Playing straight with the console."}[now])
			}
		}
	}()
	packet := make([]byte, 1500)
	for {
		n, from, err := allocation.ReadFrom(packet)
		if err != nil {
			return
		}
		mu.Lock()
		if who, ok := from.(*net.UDPAddr); ok && linkAt != nil && who.IP.Equal(linkAt.IP) && who.Port == linkAt.Port {
			linkHeard = time.Now()
			batch(packet[:n])
		}
		mu.Unlock()
	}
}
