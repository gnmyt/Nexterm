import { useEffect, useRef, useState } from "react";
import Icon from "@mdi/react";
import { mdiArrowDown, mdiArrowUp, mdiClose, mdiFormatLetterCase, mdiFormatLetterMatches, mdiRegex } from "@mdi/js";
import { useTranslation } from "react-i18next";
import "./styles.sass";

const DECORATIONS = {
    matchBackground: "#5C4A1A",
    matchOverviewRuler: "#B8892B",
    activeMatchBackground: "#F5A04A",
    activeMatchBorder: "#FFFFFF",
    activeMatchColorOverviewRuler: "#F5A04A",
};

const isValidRegex = (pattern) => {
    try {
        new RegExp(pattern);
        return true;
    } catch {
        return false;
    }
};

const SearchToggle = ({ icon, label, active, onToggle }) => (
    <button type="button" className={`terminal-search__button ${active ? "active" : ""}`} onClick={onToggle}
            aria-pressed={active} aria-label={label} title={label}>
        <Icon path={icon} />
    </button>
);

export const TerminalSearch = ({ searchAddonRef, results, focusToken, onClose }) => {
    const inputRef = useRef(null);
    const [query, setQuery] = useState("");
    const [caseSensitive, setCaseSensitive] = useState(false);
    const [wholeWord, setWholeWord] = useState(false);
    const [regex, setRegex] = useState(false);
    const { t } = useTranslation();

    const invalid = regex && !isValidRegex(query);
    const searchable = query.length > 0 && !invalid;

    const find = (direction, incremental = false) => {
        if (!searchable) return;
        const options = { caseSensitive, wholeWord, regex, incremental, decorations: DECORATIONS };
        if (direction === "previous") searchAddonRef.current?.findPrevious(query, options);
        else searchAddonRef.current?.findNext(query, options);
    };

    useEffect(() => {
        inputRef.current?.focus();
        inputRef.current?.select();
    }, [focusToken]);

    useEffect(() => {
        if (searchable) find("next", true);
        else searchAddonRef.current?.clearDecorations();
    }, [query, caseSensitive, wholeWord, regex]);

    const handleKeyDown = (event) => {
        event.stopPropagation();
        if (event.key === "Escape") {
            event.preventDefault();
            onClose();
        } else if (event.key === "Enter") {
            event.preventDefault();
            find(event.shiftKey ? "previous" : "next");
        }
    };

    const describeResults = () => {
        if (!searchable) return "";
        if (!results || results.resultCount === 0) return t("servers.terminalSearch.noResults");
        if (results.resultIndex < 0) return `${results.resultCount}+`;
        return `${results.resultIndex + 1}/${results.resultCount}`;
    };

    return (
        <div className={`terminal-search ${invalid ? "invalid" : ""}`} role="search" onKeyDown={handleKeyDown}
             onMouseDown={(event) => event.stopPropagation()} onContextMenu={(event) => event.stopPropagation()}>
            <input ref={inputRef} type="text" value={query} spellCheck={false} autoComplete="off"
                   placeholder={t("servers.terminalSearch.placeholder")}
                   aria-label={t("servers.terminalSearch.placeholder")}
                   onChange={(event) => setQuery(event.target.value)} />
            <span className="terminal-search__results" aria-live="polite">{describeResults()}</span>
            <SearchToggle icon={mdiFormatLetterCase} label={t("servers.terminalSearch.caseSensitive")}
                          active={caseSensitive} onToggle={() => setCaseSensitive(value => !value)} />
            <SearchToggle icon={mdiFormatLetterMatches} label={t("servers.terminalSearch.wholeWord")}
                          active={wholeWord} onToggle={() => setWholeWord(value => !value)} />
            <SearchToggle icon={mdiRegex} label={t("servers.terminalSearch.regex")}
                          active={regex} onToggle={() => setRegex(value => !value)} />
            <span className="terminal-search__divider" />
            <button type="button" className="terminal-search__button" onClick={() => find("previous")}
                    disabled={!searchable} aria-label={t("servers.terminalSearch.previous")}
                    title={t("servers.terminalSearch.previous")}>
                <Icon path={mdiArrowUp} />
            </button>
            <button type="button" className="terminal-search__button" onClick={() => find("next")}
                    disabled={!searchable} aria-label={t("servers.terminalSearch.next")}
                    title={t("servers.terminalSearch.next")}>
                <Icon path={mdiArrowDown} />
            </button>
            <button type="button" className="terminal-search__button" onClick={onClose}
                    aria-label={t("common.close")} title={t("common.close")}>
                <Icon path={mdiClose} />
            </button>
        </div>
    );
};
