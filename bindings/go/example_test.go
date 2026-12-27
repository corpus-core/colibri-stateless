// Copyright (c) 2025,2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

package colibri_test

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"time"

	colibri "github.com/corpus-core/colibri-stateless-go/v3"
)

func Example() {
	client, err := colibri.New(colibri.Mainnet)
	if err != nil {
		log.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()

	result, err := client.RPC(ctx, "eth_getBalance", "0xd8dA6BF26964aF9D7eEd9e03E53415D37aA96045", "latest")
	if err != nil {
		log.Fatal(err)
	}
	var balance string
	if err := json.Unmarshal(result, &balance); err != nil {
		log.Fatal(err)
	}
	fmt.Println("verified balance:", balance)
}

func ExampleClient_RPC_revert() {
	client, err := colibri.New(colibri.Mainnet)
	if err != nil {
		log.Fatal(err)
	}
	call := map[string]string{
		"to":   "0xA0b86991c6218b36c1d19D4a2e9Eb0cE3606eB48",
		"data": "0xa9059cbb",
	}
	_, err = client.RPC(context.Background(), "eth_call", call, "latest")

	var revert *colibri.RevertError
	if errors.As(err, &revert) {
		fmt.Println("the contract reverted with", revert.Data)
	}
}

func ExampleClient_CreateProof() {
	ctx := context.Background()

	// One process creates the proof from its own nodes ...
	prover, err := colibri.New(colibri.Mainnet,
		colibri.WithEthRPCs("https://rpc.example.com"),
		colibri.WithBeaconAPIs("https://beacon.example.com"))
	if err != nil {
		log.Fatal(err)
	}
	proof, err := prover.CreateProof(ctx, "eth_getBlockByNumber", "latest", false)
	if err != nil {
		log.Fatal(err)
	}

	// ... and another one verifies it without trusting the first.
	verifier, err := colibri.New(colibri.Mainnet)
	if err != nil {
		log.Fatal(err)
	}
	block, err := verifier.VerifyProof(ctx, proof, "eth_getBlockByNumber", "latest", false)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(string(block))
}

func ExampleClient_RunLightClient() {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	client, err := colibri.New(colibri.Mainnet, colibri.WithProverMode(colibri.ProverLightClient))
	if err != nil {
		log.Fatal(err)
	}
	go client.RunLightClient(ctx, colibri.LightClientOptions{
		OnError: func(err error) { log.Print("light client: ", err) },
	})

	result, err := client.RPC(ctx, "eth_blockNumber")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println(string(result))
}
