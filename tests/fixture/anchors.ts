export interface TextAnchor {
    readonly path: string;
    readonly anchor: string;
}

export type AnchorChange =
    | { replace: string; with: string }
    | { after: string; insert: string }
    | { before: string; insert: string }
    | { remove: string };

export function at(path: string, anchor: string): TextAnchor {
    return { path, anchor };
}

function uniqueSpan(text: string, snippet: string, where: string): { begin: number; end: number } {
    const begin = text.indexOf(snippet);
    if (snippet === "" || begin < 0) {
        throw new Error(`${where} has no ${JSON.stringify(snippet)}`);
    }
    if (text.includes(snippet, begin + 1)) {
        throw new Error(`${where} has ${JSON.stringify(snippet)} more than once`);
    }
    return { begin, end: begin + snippet.length };
}

export function locateOffset(text: string, anchor: TextAnchor): number {
    const bar = anchor.anchor.indexOf("|");
    if (bar >= 0 && anchor.anchor.includes("|", bar + 1)) {
        throw new Error(`anchor ${JSON.stringify(anchor.anchor)} has more than one cursor`);
    }
    const snippet = bar < 0 ? anchor.anchor : anchor.anchor.slice(0, bar) + anchor.anchor.slice(bar + 1);
    const cursor = bar < 0 ? 0 : bar;
    return uniqueSpan(text, snippet, anchor.path).begin + cursor;
}

export function toEditPair(change: AnchorChange): { oldString: string; newString: string } {
    if ("replace" in change) return { oldString: change.replace, newString: change.with };
    if ("after" in change) return { oldString: change.after, newString: change.after + change.insert };
    if ("before" in change) return { oldString: change.before, newString: change.insert + change.before };
    return { oldString: change.remove, newString: "" };
}

export function applyAnchorChange(text: string, change: AnchorChange, where: string): string {
    const { oldString, newString } = toEditPair(change);
    const { begin, end } = uniqueSpan(text, oldString, where);
    return text.slice(0, begin) + newString + text.slice(end);
}
