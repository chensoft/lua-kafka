# lua-kafka

Lua bindings for Apache Kafka librdkafka library

## Prepare

#### Debian/Ubuntu

```shell
apt install librdkafka-dev
```

#### MacOS

```shell
brew install librdkafka
```

#### Other OS

see https://github.com/edenhill/librdkafka

## Install

build with cmake or run `luarocks install kafka`

## Kafka

* producer(app_conf)
* consumer(app_conf)

## Producer

* produce(topic, payload)
* poll(timeout_ms)
* flush(timeout_ms)
* delivery_failures() -- count of delivery failures since the last call (resets to 0)
* close()

```lua
local settings = {["bootstrap.servers"] = "localhost:9092"}
local producer = require("kafka").producer(settings)

for i = 1, 100 do
    print("send message " .. i)
    producer:produce("hello1", "Hello World! " .. i)
    producer:produce("hello2", i .. " Hello World!")
end

producer:poll(5000)
producer:close()
```

## Consumer

* subscribe(...)  // topics
* poll(timeout_ms)
* close()

```lua
local settings = {["bootstrap.servers"] = "localhost:9092", ["group.id"] = "1", ["auto.offset.reset"] = "earliest"}
local consumer = require("kafka").consumer(settings)

consumer:subscribe("hello1", "hello2")

while true do
    local message = consumer:poll(1000)
    if message then
        print(string.format("recv message topic %s, partition %d, payload %s, key %s, offset %d", message.topic, message.partition, message.payload, message.key, message.offset))
    end
end
```

## License

lua-kafka is released under the MIT License. See the LICENSE file for more information.

## Contact

You can contact me by email: admin@chensoft.com.

### Retaining failed messages

`producer:produce(topic, payload [, tag])` accepts an optional tag string. When librdkafka
reports a delivery failure (for example the broker was unreachable for longer than
`message.timeout.ms`) the message is retained, up to 20000 per producer, until the caller takes it:

```lua
p:produce("topic", payload, "record-123")
p:flush(10000)                        -- or p:poll(0) periodically
for _, m in ipairs(p:failed_messages()) do
  -- m.topic, m.err, and m.tag (tagged message) or m.payload (untagged message)
end
p:failed_overflow()                   -- failures dropped because the list was full; resets
```

`failed_messages([max])` removes what it returns. `delivery_failures()` keeps counting every
failure, retained or not. Poll or flush regularly: delivery reports are only processed then.

`close()` (and garbage collection) discards whatever is still queued or in flight. To keep those
messages, call `purge()` first: it fails them at once and serves their delivery reports, so they
are retained and counted like any other failure (a message purged in flight may still have been
delivered):

```lua
p:flush(1000)
p:purge()
local failed = p:failed_messages()
p:close()
```
