implement Awmsh;

include "sys.m";
	sys: Sys;
include "draw.m";
include "tk.m";
	tk: Tk;
include "tkclient.m";
	tkclient: Tkclient;
include "string.m";
	str: String;
include "sh.m";
include "keyboard.m";
include "awmcommands.m";

Awmsh: module
{
	init: fn(ctxt: ref Draw->Context, argv: list of string);
};

Historysize: con 32;
Shellcommands: con "cd clear exit help ls " + Awmcommands;
Nointerrupt, Pendinginterrupt, Interrupted: con iota;

init(ctxt: ref Draw->Context, nil: list of string)
{
	sys = load Sys Sys->PATH;
	tk = load Tk Tk->PATH;
	tkclient = load Tkclient Tkclient->PATH;
	str = load String String->PATH;
	if(ctxt == nil || sys == nil || tk == nil || tkclient == nil || str == nil)
		raise "fail:cannot start Shell";
	if(sys->pctl(Sys->FORKNS | Sys->NEWPGRP, nil) < 0)
		raise "fail:cannot isolate Shell";
	sys->chdir("/usr/inferno");
	tkclient->init();
	(top, title) := tkclient->toplevel(ctxt, "", "Shell", Tkclient->Appl);
	action := chan of string;
	tk->namechan(top, action, "shell");
	widgets(top);
	prompt(top);
	tkclient->startinput(top, "ptr" :: "kbd" :: nil);
	tkclient->onscreen(top, "place");
	cmd(top, "focus .ft.t; update");

	wm := top.ctxt;
	wreq := top.wreq;
	output := chan of string;
	done := chan[1] of string;
	started := chan of int;
	release: chan of int;
	control: ref Sys->FD;
	running := 0;
	stopping := Nointerrupt;
	closing := 0;
	history := array[Historysize] of string;
	next := 0;
	count := 0;
	offset := 0;
	draft, line: string;
	cursor := 0;
	for(;;){
		a: string;
		alt {
			p := <-wm.ptr =>
				if(p != nil){
					tk->pointer(top, *p);
					if(!running && (p.buttons & 1) != 0 &&
					   tk->cmd(top, ".ft.t compare insert >= input") == "1"){
						prefix := tk->cmd(top, ".ft.t get input insert");
						cursor = len prefix;
						if(cursor > len line)
							cursor = len line;
					}
				}
			key := <-wm.kbd =>
				if(key == 3){
					if(running)
						a = "stop";
					else
						a = "snarf";
				}else if(!running){
					before := cursor;
					case key {
					'\n' or '\r' => a = "run";
					'\t' => a = "complete";
					Keyboard->Up => a = "older";
					Keyboard->Down => a = "newer";
					Keyboard->Left =>
						if(cursor > 0)
							cursor--;
					Keyboard->Right =>
						if(cursor < len line)
							cursor++;
					Keyboard->Home or 1 => cursor = 0;
					Keyboard->End or 5 => cursor = len line;
					'\b' =>
						if(cursor > 0){
							left := line[:cursor-1];
							right := line[cursor:];
							line = left + right;
							cursor--;
						}
					Keyboard->Del =>
						if(cursor < len line){
							left := line[:cursor];
							right := line[cursor+1:];
							line = left + right;
							a = "redraw";
						}
					21 =>
						line = nil;
						cursor = 0;
						a = "redraw";
					22 => a = "paste";
					* =>
						if(key >= ' ' && key != 127 &&
						   (key < Keyboard->Spec || key >= Keyboard->Spec+16r300)){
							left := line[:cursor];
							left[len left] = key;
							right := line[cursor:];
							line = left + right;
							cursor++;
						}
					}
					if(cursor != before)
						a = "redraw";
				}
			s := <-wm.ctl or s = <-wreq or s = <-title =>
				if(s == "exit"){
					if(!running)
						return;
					closing = 1;
					if(stopping == Nointerrupt)
						stopping = interrupt(top, control);
				}else if(s != nil)
					tkclient->wmctl(top, s);
			pid := <-started =>
				path := "/prog/" + string pid + "/ctl";
				control = sys->open(path, Sys->OWRITE);
				if(control != nil && stopping == Pendinginterrupt)
					stopping = interrupt(top, control);
			chunk := <-output =>
				append(top, chunk);
			finished := <-done =>
				release <-= 1;
				release = nil;
				control = nil;
				if(closing)
					return;
				running = 0;
				if(stopping == Interrupted)
					append(top, "Interrupted.\n");
				else if(finished != nil)
					append(top, finished);
				stopping = Nointerrupt;
				prompt(top);
			a = <-action =>
				;
		}
		if(a == "stop" && running && stopping == Nointerrupt)
			stopping = interrupt(top, control);
		if(a == "snarf"){
			selected := tk->cmd(top, ".ft.t tag ranges sel");
			if(selected != nil){
				text := tk->cmd(top, ".ft.t get sel.first sel.last");
				tkclient->snarfput(text);
			}
		}
		if(a == nil || running)
			continue;
		if(a == "redraw"){
			showline(top, line, cursor);
			continue;
		}
		if(a == "paste"){
			text := tkclient->snarfget();
			for(i := 0; i < len text; i++)
				if(text[i] == '\n' || text[i] == '\r')
					text[i] = ' ';
			left := line[:cursor];
			right := line[cursor:];
			line = left + text + right;
			cursor += len text;
			showline(top, line, cursor);
			continue;
		}
		if(a == "complete"){
			line = complete(top, line);
			cursor = len line;
			showline(top, line, cursor);
			continue;
		}
		if(a == "older" || a == "newer"){
			if(a == "older" && offset < count){
				if(offset == 0)
					draft = line;
				offset++;
			}else if(a == "newer" && offset > 0)
				offset--;
			else
				continue;
			line = draft;
			if(offset > 0){
				slot := (next + Historysize - offset) % Historysize;
				line = history[slot];
			}
			cursor = len line;
			showline(top, line, cursor);
			continue;
		}
		if(a != "run")
			continue;
		args := str->unquoted(line);
		append(top, "\n");
		if(args == nil){
			line = nil;
			cursor = 0;
			offset = 0;
			draft = nil;
			prompt(top);
			continue;
		}
		last := (next + Historysize - 1) % Historysize;
		previous := history[last];
		if(count == 0 || previous != line){
			history[next] = line;
			next = (next + 1) % Historysize;
			if(count < Historysize)
				count++;
		}
		offset = 0;
		draft = nil;
		line = nil;
		cursor = 0;
		builtin := hd args;
		if(builtin == "cd"){
			path := "/usr/inferno";
			if(tl args != nil)
				path = hd tl args;
			if(sys->chdir(path) < 0){
				err := sys->sprint("cd: %r\n");
				append(top, err);
			}
			prompt(top);
			continue;
		}
		if(builtin == "clear"){
			cmd(top, ".ft.t delete 1.0 end");
			prompt(top);
			continue;
		}
		if(builtin == "exit"){
			tkclient->wmctl(top, "exit");
			return;
		}
		if(builtin == "help"){
			if(tl args != nil)
				spawn manual(ctxt, args);
			else{
				usage := "Built in: cd [dir], ls [dir], clear, help [topic], exit\n" +
					"Inferno commands: " + Awmcommands + "\n" +
					"Tab completes a command name. Up/Down recall commands.\n" +
					"Ctrl+C or interrupt in the menu stops the running command.\n" +
					"Use single quotes around arguments with spaces.\n";
				append(top, usage);
			}
			prompt(top);
			continue;
		}
		pipes := array[2] of ref Sys->FD;
		if(sys->pipe(pipes) < 0){
			err := sys->sprint("pipe: %r\n");
			append(top, err);
			prompt(top);
			continue;
		}
		reader := pipes[0];
		writer := pipes[1];
		status := chan[1] of string;
		release = chan[1] of int;
		running = 1;
		spawn supervise(ctxt, args, writer, started, release, status);
		spawn display(reader, output, status, done);
		pipes = nil;
		writer = nil;
		reader = nil;
	}
}

manual(ctxt: ref Draw->Context, args: list of string)
{
	app := load Command "/dis/wm/help.dis";
	if(app != nil)
		app->init(ctxt, args);
}

widgets(top: ref Tk->Toplevel)
{
	cmd(top, "menu .m");
	cmd(top, ".m add command -text paste -command {send shell paste}");
	cmd(top, ".m add command -text snarf -command {send shell snarf}");
	cmd(top, ".m add command -text interrupt -command {send shell stop}");
	cmd(top, "frame .ft; pack .ft -fill both -expand 1");
	cmd(top, "text .ft.t -width 350 -height 210 -bd 1 -relief flat -bg white " +
		"-selectforeground black -selectbackground #CCCCCC -yscrollcommand {.ft.scroll set}");
	cmd(top, ".ft.t tag configure sel -relief flat");
	cmd(top, "scrollbar .ft.scroll -command {.ft.t yview}");
	cmd(top, "pack .ft.scroll -side left -fill y; pack .ft.t -fill both -expand 1");
	cmd(top, "bind .ft.t <Button-2> {.m post %X %Y}");
	cmd(top, "bind .ft.t <Button-3> {.m post %X %Y}");
}

prompt(top: ref Tk->Toplevel)
{
	append(top, "; ");
	cmd(top, ".ft.t mark set input end; .ft.t mark gravity input left; .ft.t mark set insert end; update");
}

showline(top: ref Tk->Toplevel, line: string, cursor: int)
{
	cmd(top, ".ft.t delete input end");
	if(line != nil){
		command := ".ft.t insert end '" + line;
		cmd(top, command);
	}
	pos := len line - cursor;
	command := ".ft.t mark set insert end-" + string pos + "chars; .ft.t see insert; update";
	cmd(top, command);
}

complete(top: ref Tk->Toplevel, line: string): string
{
	if(line == nil)
		return line;
	(nil, names) := sys->tokenize(Shellcommands, " ");
	count := 0;
	common := "";
	choices := "";
	for(; names != nil; names = tl names){
		name := hd names;
		if(!str->prefix(line, name))
			continue;
		if(count == 0){
			common = name;
			choices = name;
		}else{
			n := len common;
			if(n > len name)
				n = len name;
			i := len line;
			while(i < n && common[i] == name[i])
				i++;
			common = common[:i];
			choices += " " + name;
		}
		count++;
	}
	if(count == 1)
		return common + " ";
	if(len common > len line)
		return common;
	if(count > 1){
		listing := "\n" + choices + "\n";
		append(top, listing);
		prompt(top);
	}
	return line;
}

interrupt(top: ref Tk->Toplevel, control: ref Sys->FD): int
{
	if(control == nil)
		return Pendinginterrupt;
	request := array of byte "killgrp";
	if(sys->write(control, request, len request) != len request){
		err := sys->sprint("Stop: %r\n");
		append(top, err);
		return Nointerrupt;
	}
	return Interrupted;
}

supervise(ctxt: ref Draw->Context, args: list of string, writer: ref Sys->FD,
	started, release: chan of int, status: chan of string)
{
	pid := sys->pctl(Sys->NEWPGRP, nil);
	if(pid < 0){
		status <-= "Cannot create command group\n";
		return;
	}
	started <-= pid;
	spawn execute(ctxt, args, writer, status);
	# Keep a process group leader available until the Shell drains the output.
	writer = nil;
	<-release;
}

execute(ctxt: ref Draw->Context, args: list of string, writer: ref Sys->FD, done: chan of string)
{
	# Only this command receives the console pipe and the null input FD.
	if(sys->pctl(Sys->FORKFD | Sys->FORKNS, nil) < 0){
		done <-= "Cannot isolate command\n";
		return;
	}
	number := writer.fd;
	if(sys->dup(number, 1) < 0 || sys->dup(number, 2) < 0){
		done <-= "Cannot redirect command output\n";
		return;
	}
	writer = nil;
	input := sys->open("/dev/null", Sys->OREAD);
	if(input == nil){
		done <-= "Cannot open command input\n";
		return;
	}
	number = input.fd;
	if(sys->dup(number, 0) < 0){
		done <-= "Cannot redirect command input\n";
		return;
	}
	input = nil;
	result := "";
	{
		result = run(ctxt, args);
	} exception {
	"*" =>
		result = "Command failed\n";
	}
	done <-= result;
}

run(ctxt: ref Draw->Context, args: list of string): string
{
	name := hd args;
	if(name == "ls"){
		path := ".";
		if(tl args != nil)
			path = hd tl args;
		return listdir(path);
	}
	path := name;
	if(len path < 4 || path[len path-4:] != ".dis")
		path += ".dis";
	if(path[0] != '/')
		path = "/dis/" + path;
	app := load Command path;
	if(app == nil)
		return sys->sprint("%s: %r\n", name);
	app->init(ctxt, args);
	return nil;
}

listdir(path: string): string
{
	fd := sys->open(path, Sys->OREAD);
	if(fd == nil)
		return sys->sprint("ls: %r\n");
	out := sys->fildes(1);
	for(;;){
		(n, rows) := sys->dirread(fd);
		if(n < 0)
			return sys->sprint("ls: %r\n");
		if(n == 0)
			break;
		for(i := 0; i < n; i++){
			name := rows[i].name;
			sys->fprint(out, "%s\n", name);
		}
	}
	return nil;
}

display(reader: ref Sys->FD, output, status, done: chan of string)
{
	buf := array[4096] of byte;
	for(;;){
		n := sys->read(reader, buf, len buf);
		if(n <= 0)
			break;
		chunk := string buf[0:n];
		output <-= chunk;
	}
	s: string;
	alt {
	s = <-status =>;
	* =>;
	}
	done <-= s;
}

append(top: ref Tk->Toplevel, text: string)
{
	command := ".ft.t insert end '" + text;
	cmd(top, command);
	cmd(top, ".ft.t see end; update");
}

cmd(top: ref Tk->Toplevel, command: string)
{
	err := tk->cmd(top, command);
	if(err != nil && err[0] == '!')
		raise "fail:Shell: " + err;
}
