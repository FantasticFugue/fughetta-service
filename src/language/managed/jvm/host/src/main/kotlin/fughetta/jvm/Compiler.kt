package fughetta.jvm

import java.nio.file.Path
import kotlinx.serialization.json.*

fun serve(compile: (Path) -> JsonObject) {
    val output = System.out
    System.setOut(System.err)
    JsonLines().serve(System.`in`, output) { params ->
        compile(Path.of(params.getValue("manifest").jsonPrimitive.content))
    }
}
