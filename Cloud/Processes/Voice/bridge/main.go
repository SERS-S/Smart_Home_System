package main

import (
	"context"
	"crypto/tls"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"os"
	"strings"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/gorilla/websocket"
	stt "github.com/yandex-cloud/go-genproto/yandex/cloud/ai/stt/v3"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials"
	"google.golang.org/grpc/metadata"
)

var listenAddress = "127.0.0.1:9001"
var brokerAddress = "tcp://127.0.0.1:1883"
var upgrader = websocket.Upgrader{CheckOrigin: func(*http.Request) bool { return true }}

func speech(ctx context.Context, client stt.RecognizerClient, key, folder string, frames <-chan []byte, publisher mqtt.Client) {
	for ctx.Err() == nil {
		md := metadata.Pairs("authorization", "Api-Key "+key)
		if folder != "" {
			md.Append("x-folder-id", folder)
		}
		sc, cancel := context.WithTimeout(metadata.NewOutgoingContext(ctx, md), 290*time.Second)
		stream, err := client.RecognizeStreaming(sc)
		if err != nil {
			cancel()
			log.Printf("SpeechKit connection: %v", err)
			select {
			case <-ctx.Done():
				return
			case <-time.After(time.Second):
			}
			continue
		}
		opts := &stt.StreamingOptions{RecognitionModel: &stt.RecognitionModelOptions{Model: "general", AudioFormat: &stt.AudioFormatOptions{AudioFormat: &stt.AudioFormatOptions_RawAudio{RawAudio: &stt.RawAudio{AudioEncoding: stt.RawAudio_LINEAR16_PCM, SampleRateHertz: 16000, AudioChannelCount: 1}}}, LanguageRestriction: &stt.LanguageRestrictionOptions{RestrictionType: stt.LanguageRestrictionOptions_WHITELIST, LanguageCode: []string{"ru-RU"}}}}
		err = stream.Send(&stt.StreamingRequest{Event: &stt.StreamingRequest_SessionOptions{SessionOptions: opts}})
		if err != nil {
			cancel()
			log.Printf("SpeechKit options: %v", err)
			continue
		}
		done := make(chan error, 1)
		go func() {
			for {
				response, e := stream.Recv()
				if e != nil {
					done <- e
					return
				}
				if final := response.GetFinal(); final != nil && len(final.Alternatives) > 0 {
					text := strings.TrimSpace(final.Alternatives[0].Text)
					if text != "" {
						payload, _ := json.Marshal(map[string]string{"text": text})
						t := publisher.Publish("voice/home/data", 1, false, payload)
						if !t.WaitTimeout(3 * time.Second) {
							log.Print("MQTT publish timeout")
						} else if t.Error() != nil {
							log.Printf("MQTT publish: %v", t.Error())
						}
					}
				}
			}
		}()
		running := true
		for running {
			select {
			case <-ctx.Done():
				cancel()
				return
			case <-sc.Done():
				running = false
			case e := <-done:
				if e != io.EOF {
					log.Printf("SpeechKit receive: %v", e)
				}
				running = false
			case frame, ok := <-frames:
				if !ok {
					stream.CloseSend()
					select {
					case <-done:
					case <-time.After(3 * time.Second):
					}
					cancel()
					return
				}
				if e := stream.Send(&stt.StreamingRequest{Event: &stt.StreamingRequest_Chunk{Chunk: &stt.AudioChunk{Data: frame}}}); e != nil {
					log.Printf("SpeechKit send: %v", e)
					running = false
				}
			}
		}
		stream.CloseSend()
		cancel()
		select {
		case <-ctx.Done():
			return
		case <-time.After(time.Second):
		}
	}
}
func main() {
	key := os.Getenv("SPEECHKIT_API_KEY")
	if key == "" {
		log.Fatal("SPEECHKIT_API_KEY is required")
	}
	folder := os.Getenv("SPEECHKIT_FOLDER_ID")
	conn, err := grpc.NewClient("stt.api.cloud.yandex.net:443", grpc.WithTransportCredentials(credentials.NewTLS(&tls.Config{MinVersion: tls.VersionTLS12})))
	if err != nil {
		log.Fatal(err)
	}
	defer conn.Close()
	publisher := mqtt.NewClient(mqtt.NewClientOptions().AddBroker(brokerAddress).SetAutoReconnect(true))
	token := publisher.Connect()
	if !token.WaitTimeout(15 * time.Second) {
		log.Fatal("MQTT connect timeout")
	}
	if token.Error() != nil {
		log.Fatal(token.Error())
	}
	defer publisher.Disconnect(1000)
	http.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		ws, e := upgrader.Upgrade(w, r, nil)
		if e != nil {
			return
		}
		defer ws.Close()
		ws.SetReadLimit(3200)
		ws.SetReadDeadline(time.Now().Add(24 * time.Hour))
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		frames := make(chan []byte, 50)
		done := make(chan struct{})
		go func() { defer close(done); speech(ctx, stt.NewRecognizerClient(conn), key, folder, frames, publisher) }()
		for {
			kind, data, e := ws.ReadMessage()
			if e != nil {
				break
			}
			ws.SetReadDeadline(time.Now().Add(24 * time.Hour))
			if kind == websocket.TextMessage && string(data) == "stop" {
				break
			}
			if kind != websocket.BinaryMessage || len(data) == 0 || len(data)%2 != 0 {
				break
			}
			select {
			case frames <- data:
			default:
				log.Print("SpeechKit audio queue full")
			}
		}
		close(frames)
		select {
		case <-done:
		case <-time.After(5 * time.Second):
			cancel()
		}
	})
	log.Printf("Voice WebSocket listening on %s", listenAddress)
	log.Fatal(http.ListenAndServe(listenAddress, nil))
}
