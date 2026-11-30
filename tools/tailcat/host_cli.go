package main

import (
	"context"
	"flag"
	"fmt"
	"log"
	"os"
	"os/signal"

	"github.com/tailscale/tailcat"
	"tailscale.com/types/key"
)

func main() {
	base := flag.Int("base-port", 47989, "Sunshine GameStream base port")
	allowed := flag.String("allow", "", "Required Tailcat client node public key")
	derpMap := flag.String("derp-map-url", "", "Optional DERP map URL")
	flag.Parse()
	ports, err := channels(*base)
	if err != nil {
		log.Fatal(err)
	}
	var peer key.NodePublic
	if err := peer.UnmarshalText([]byte(*allowed)); err != nil || peer.IsZero() {
		log.Fatal("provide the Android client's Tailcat public key with -allow")
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()
	if err := checkSunshine(ctx, *base); err != nil {
		log.Fatal(err)
	}
	server := &tailcat.Server{
		DERPMapURL:  *derpMap,
		AllowClient: func(client key.NodePublic) bool { return client == peer },
	}
	if err := serve(ctx, server, ports, func(address tailcat.Addr) {
		fmt.Println(address)
	}); err != nil {
		log.Fatal(err)
	}
}
